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
 * vrt_test.c - tests for VMSRT's zones (LIB$ virtual memory), array
 * descriptors (VRT$ARRAY_) and strings (STR$): what a zone refuses, what a
 * damaged block or link does, and that a descriptor STR$ does not read ends
 * the process. vrt_mem_test.c tests the block moves, the guard pages and
 * the report of every kind of program error.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <pthread.h>

#include "descrip.h"
#include "ssdef.h"
#include "libdef.h"
#include "libvmdef.h"
#include "strdef.h"
#include "lib$routines.h"
#include "str$routines.h"
#include "vrt$routines.h"
#include "vrt_int.h"      /* vrt$$fill: VMSRT's fill, not the C library's memset */

static int g_checks, g_fails;
#define CHECK(c, msg) do { g_checks++; if (c) printf("  ok   %s\n", msg); \
    else { g_fails++; printf("  FAIL %s  (%s:%d)\n", msg, __FILE__, __LINE__); } } while (0)

/* ================================================================== */
static sigjmp_buf g_jb;
static void segv_catch(int s) { siglongjmp(g_jb, s); }

#define SHOWBUF 4096
static unsigned int collect_line(struct dsc$descriptor *d, void *arg)
{
    char *buf = (char *) arg;
    size_t have = strlen(buf);
    if (have + d->dsc$w_length + 2 < SHOWBUF) {
        memcpy(buf + have, d->dsc$a_pointer, d->dsc$w_length);
        buf[have + d->dsc$w_length] = '\n';
        buf[have + d->dsc$w_length + 1] = '\0';
    }
    return SS$_NORMAL;
}

/* damaged list links: refused before they are followed.
 *
 * "No fault" is a statement about every build, not about the optimised one:
 * a read through a wild link, of a value that is of no use, is left out by
 * an optimising compiler, and this test passes with it - while the routine
 * faults in the build without optimisation and in gcc 14's build for the
 * address sanitizer. The Makefile therefore runs this
 * program in a third build, at -O0, and the links below also point to
 * places inside the zone that are no block (an odd address in a block's
 * own bytes), where only the examination of the entry refuses them. */
static void test_zone_links(void)
{
    unsigned int zf = 0, zq = 0;
    int ff = LIB$K_VM_FIRST_FIT, qf = LIB$K_VM_QUICK_FIT, qarg = 8, n = 64;
    void *a, *b, *c, *x, *y;
    char show[SHOWBUF];

    printf("== damaged free and lookaside links\n");
    lib$create_vm_zone(&zf, &ff, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                       NULL, NULL, NULL);
    lib$get_vm(&n, &a, &zf);
    lib$get_vm(&n, &b, &zf);
    lib$get_vm(&n, &c, &zf);
    lib$free_vm(&n, &b, &zf);                    /* b: head of the free list */
    *(void **) ((char *) b - 16) = (void *) 16;  /* its "next" link: wild    */
    CHECK(lib$verify_vm_zone(&zf) == LIB$_BADZONE,
          "LIB$VERIFY_VM_ZONE: wild free-list link -> LIB$_BADZONE, no fault");
    show[0] = 0;
    CHECK(lib$show_vm_zone(&zf, (int[]) { 3 }, collect_line, show) == SS$_NORMAL &&
          strstr(show, "Free block") == NULL,
          "LIB$SHOW_VM_ZONE: the entry with the wild link is not listed and not followed, no fault");
    *(void **) ((char *) b - 16) = (char *) c + 1;   /* inside the zone, no block */
    CHECK(lib$verify_vm_zone(&zf) == LIB$_BADZONE,
          "LIB$VERIFY_VM_ZONE: free-list link to an odd address inside the zone -> LIB$_BADZONE");
    show[0] = 0;
    CHECK(lib$show_vm_zone(&zf, (int[]) { 3 }, collect_line, show) == SS$_NORMAL &&
          strstr(show, "Free block") == NULL,
          "LIB$SHOW_VM_ZONE: ... not listed and not followed either");
    lib$delete_vm_zone(&zf);

    lib$create_vm_zone(&zq, &qf, &qarg, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                       NULL, NULL, NULL);
    lib$get_vm(&n, &x, &zq);
    lib$free_vm(&n, &x, &zq);                    /* parked on a lookaside list */
    *(void **) ((char *) x - 16) = (char *) x + 1;   /* inside the zone, no block */
    CHECK(lib$verify_vm_zone(&zq) == LIB$_BADZONE,
          "LIB$VERIFY_VM_ZONE: lookaside link to an odd address inside the zone -> LIB$_BADZONE");
    *(void **) ((char *) x - 16) = (void *) 16;  /* its link: wild             */
    CHECK(lib$verify_vm_zone(&zq) == LIB$_BADZONE,
          "LIB$VERIFY_VM_ZONE: wild lookaside link -> LIB$_BADZONE, no fault");
    /* the link is in the parked block's keyed sum: the block that carries
     * the wild link is refused itself, not only the one it leads to */
    CHECK(lib$get_vm(&n, &y, &zq) == LIB$_BADTAGVAL,
          "LIB$GET_VM: wild lookaside link -> LIB$_BADTAGVAL, no fault");
    lib$delete_vm_zone(&zq);
}

static void test_zones(void)
{
    unsigned int zid = 0, st, ctx = 0, found = 0, z2;
    int alg = LIB$K_VM_FIRST_FIT, n, i;
    unsigned int ext = 8, flags = LIB$M_VM_GET_FILL0;
    void *p[600];
    int sz[600];
    uint64_t mapped, inuse, blocks;
    char show[SHOWBUF] = "";
    $DESCRIPTOR(name, "SYSPACK$WORK");

    printf("== LIB$ zones (mmap, NX)\n");
    st = lib$create_vm_zone(&zid, &alg, NULL, &flags, &ext, NULL, NULL, NULL,
                            NULL, NULL, &name, NULL, NULL);
    CHECK(st == SS$_NORMAL && zid > 0, "LIB$CREATE_VM_ZONE first fit, named");
    srand(42);
    for (i = 0; i < 600; i++) {
        sz[i] = 1 + rand() % 3000;
        st = lib$get_vm(&sz[i], &p[i], &zid);
        if (st != SS$_NORMAL) break;
        vrt$$fill(p[i], i & 0xFF, (size_t) sz[i]);
    }
    CHECK(i == 600, "600 LIB$GET_VM of random size");
    for (i = 0; i < 600; i += 2) lib$free_vm(&sz[i], &p[i], &zid);
    CHECK(lib$verify_vm_zone(&zid) == SS$_NORMAL, "LIB$VERIFY_VM_ZONE after freeing half");
    for (i = 1; i < 600; i += 2) {
        unsigned char *c = (unsigned char *) p[i];
        if (c[0] != (i & 0xFF) || c[sz[i] - 1] != (i & 0xFF)) break;
    }
    CHECK(i >= 600, "remaining blocks keep their contents");
    for (i = 1; i < 600; i += 2) lib$free_vm(&sz[i], &p[i], &zid);
    vrt$zone_stats(&zid, &mapped, &inuse, &blocks);
    CHECK(inuse == 0 && blocks == 0 && mapped > 0, "all freed, areas remain mapped");
    CHECK(lib$verify_vm_zone(&zid) == SS$_NORMAL, "zone consistent after coalescing");
    n = 100;
    lib$get_vm(&n, &p[0], &zid);
    CHECK(((unsigned char *) p[0])[50] == 0, "LIB$M_VM_GET_FILL0 clears memory");
    CHECK(lib$free_vm(&n, &p[0], &zid) == SS$_NORMAL, "free");
    CHECK(lib$free_vm(&n, &p[0], &zid) == LIB$_MEMALRFRE, "double free detected");
    {
        char local[64];
        void *lp = local + 16;
        CHECK(lib$free_vm(&n, &lp, &zid) == LIB$_BADBLOADR, "foreign address rejected");
    }
    lib$get_vm(&n, &p[0], &zid);
    i = 4000;
    CHECK(lib$free_vm(&i, &p[0], &zid) == LIB$_BADBLOSIZ, "wrong size rejected");
    lib$free_vm(&n, &p[0], &zid);

    /* NX: maps entry rw-p, named, and executing in the zone faults */
    CHECK(vrt$zone_check_nx(&zid) == SS$_NORMAL,
          "/proc/self/maps: zone areas rw-p (no x) with name VMS:SYSPACK_WORK");
    {
        FILE *f = fopen("/proc/self/maps", "r");
        char line[512];
        int seen = 0;
        while (f && fgets(line, sizeof line, f))
            if (strstr(line, "VMS:SYSPACK_WORK") && line[strcspn(line, " ") + 3] == '-') {
                if (!seen) printf("       %s", line);
                seen++;
            }
        if (f) fclose(f);
        CHECK(seen > 0, "zone name visible in /proc/self/maps");
    }
    /* VRT$ZONE_CHECK_NX reads the guard from the kernel's table: made
     * writable behind its back, the guard is gone, and the check says so */
    {
        FILE *f = fopen("/proc/self/maps", "r");
        char line[512];
        unsigned long lo = 0, hi = 0, guard = 0;
        long ps = sysconf(_SC_PAGESIZE);
        while (f && fgets(line, sizeof line, f))
            if (strstr(line, "VMS:SYSPACK_WORK") && !strstr(line, ":CTL") &&
                sscanf(line, "%lx-%lx", &lo, &hi) == 2) {
                guard = hi;
                break;
            }
        if (f) fclose(f);
        CHECK(guard && mprotect((void *) guard, (size_t) ps, PROT_READ | PROT_WRITE) == 0 &&
              vrt$zone_check_nx(&zid) == SS$_ABORT,
              "a guard page made writable behind VMSRT's back is found missing by VRT$ZONE_CHECK_NX");
        CHECK(guard && mprotect((void *) guard, (size_t) ps, PROT_NONE) == 0 &&
              vrt$zone_check_nx(&zid) == SS$_NORMAL, "... and passes again once it allows no access");
    }
    lib$get_vm(&n, &p[0], &zid);
    ((unsigned char *) p[0])[0] = 0xC3;              /* x86-64: ret */
    {
        struct sigaction sa, o1, o2;
        int caught;
        vrt$$fill(&sa, 0, sizeof sa);
        sa.sa_handler = segv_catch;
        sigaction(SIGSEGV, &sa, &o1);
        sigaction(SIGBUS, &sa, &o2);
        caught = sigsetjmp(g_jb, 1);
        if (!caught) ((void (*)(void)) p[0])();
        sigaction(SIGSEGV, &o1, NULL);
        sigaction(SIGBUS, &o2, NULL);
        CHECK(caught == SIGSEGV, "jump into zone memory -> SIGSEGV (NX bit)");
    }
    lib$free_vm(&n, &p[0], &zid);

    /* header and trailer around every allocation */
    {
        int k = 40, m = 40, ok;
        char *x, *y, orig40;
        lib$get_vm(&k, &x, &zid);
        lib$get_vm(&m, &y, &zid);
        CHECK(vrt$vm_check(&x, &zid) == SS$_NORMAL, "VRT$VM_CHECK: fresh block intact");
        /* 1 byte too far. XOR, not a constant: the trailer is keyed with a
         * random secret, so any fixed byte value is already there in one
         * run out of 256 - and writing the value that is there is not
         * damage the zone could (or should) see. */
        orig40 = x[40];
        x[40] = (char) (orig40 ^ 0x5A);
        CHECK(vrt$vm_check(&x, &zid) == LIB$_BADTAGVAL, "1-byte overrun detected (trailer)");
        CHECK(lib$free_vm(&k, &x, &zid) == LIB$_BADTAGVAL, "LIB$FREE_VM refuses damaged block");
        CHECK(lib$verify_vm_zone(&zid) == LIB$_BADTAGVAL, "LIB$VERIFY_VM_ZONE reports it");
        /* partial repair: the byte that was hit is put back, but a second
         * trailer byte has been hit as well (again XOR: always a change) */
        x[41] = (char) (x[41] ^ 0x5A);
        x[40] = orig40;
        ok = vrt$vm_check(&x, &zid) == LIB$_BADTAGVAL;
        CHECK(ok, "trailer stays damaged after partial repair");
        {
            char save[48];
            memcpy(save, x - 32, 32);
            ((uint64_t *) (void *) (x - 32))[2] = 4000;   /* forge size   */
            CHECK(vrt$vm_check(&x, &zid) == LIB$_BADTAGVAL, "manipulated header size detected");
            memcpy(x - 32, save, 32);
        }
        CHECK(lib$free_vm(&m, &y, &zid) == SS$_NORMAL, "intact neighbour can be freed");
        show[0] = 0;
        lib$show_vm_zone(&zid, (int[]) { 3 }, collect_line, show);
        CHECK(strstr(show, "DAMAGED block") != NULL && strstr(show, "trailer") != NULL,
              "LIB$SHOW_VM_ZONE lists the damaged block");
        if (!strstr(show, "DAMAGED block")) printf("%.600s\n", show);
        CHECK(lib$free_vm(&k, &x, &zid) == LIB$_BADTAGVAL, "still refused (no silent free)");
        lib$reset_vm_zone(&zid);
        CHECK(lib$verify_vm_zone(&zid) == SS$_NORMAL, "zone clean after LIB$RESET_VM_ZONE");
        {
            int a1 = 100;
            char *q;
            lib$get_vm(&a1, &q, &zid);
            a1 = 99;
            CHECK(lib$free_vm(&a1, &q, &zid) == LIB$_BADBLOSIZ, "free with different size refused");
            a1 = 100;
            lib$free_vm(&a1, &q, &zid);
        }
    }
    show[0] = 0;
    lib$show_vm_zone(&zid, (int[]) { 2 }, collect_line, show);
    CHECK(strstr(show, "SYSPACK$WORK") && strstr(show, "no execute"),
          "LIB$SHOW_VM_ZONE via action routine");

    /* QUICK_FIT, FIXED, FREQ_SIZES */
    alg = LIB$K_VM_QUICK_FIT;
    n = 16;
    st = lib$create_vm_zone(&z2, &alg, &n, NULL, NULL, NULL, NULL, NULL, NULL,
                            NULL, NULL, NULL, NULL);
    for (i = 0; i < 200; i++) { sz[i] = 1 + i % 200; lib$get_vm(&sz[i], &p[i], &z2); }
    for (i = 0; i < 200; i++) lib$free_vm(&sz[i], &p[i], &z2);
    for (i = 0; i < 200; i++) lib$get_vm(&sz[i], &p[i], &z2);
    CHECK(st == SS$_NORMAL && lib$verify_vm_zone(&z2) == SS$_NORMAL,
          "QUICK_FIT with lookaside lists consistent");
    lib$delete_vm_zone(&z2);
    alg = LIB$K_VM_FIXED;
    n = 48;
    lib$create_vm_zone(&z2, &alg, &n, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                       NULL, NULL, NULL);
    i = 64;
    CHECK(lib$get_vm(&i, &p[0], &z2) == LIB$_BADBLOSIZ, "FIXED rejects larger request");
    CHECK(lib$get_vm(&n, &p[0], &z2) == SS$_NORMAL &&
          lib$free_vm(&n, &p[0], &z2) == SS$_NORMAL &&
          lib$get_vm(&n, &p[1], &z2) == SS$_NORMAL && p[0] == p[1],
          "FIXED reuses freed block");
    lib$delete_vm_zone(&z2);
    alg = LIB$K_VM_FIRST_FIT;
    {
        unsigned int lim = 16, fl = LIB$M_VM_NO_EXTEND, init = 16;
        lib$create_vm_zone(&z2, &alg, NULL, &fl, NULL, &init, NULL, NULL, &lim,
                           NULL, NULL, NULL, NULL);
        n = 64 * 1024;
        st = lib$get_vm(&n, &p[0], &z2);
        CHECK(st == LIB$_INSVIRMEM || st == LIB$_PAGLIMEXC, "page limit / no extend enforced");
        lib$delete_vm_zone(&z2);
    }
    while (lib$find_vm_zone(&ctx, &z2) == SS$_NORMAL)
        if (z2 == zid) found = 1;
    CHECK(found, "LIB$FIND_VM_ZONE lists the zone");
    CHECK(lib$reset_vm_zone(&zid) == SS$_NORMAL, "LIB$RESET_VM_ZONE");
    CHECK(lib$delete_vm_zone(&zid) == SS$_NORMAL &&
          lib$verify_vm_zone(&zid) == LIB$_BADZONE, "LIB$DELETE_VM_ZONE");
    {
        unsigned int np = 3;
        void *pg = NULL;
        CHECK(lib$get_vm_page(&np, &pg) == SS$_NORMAL && pg &&
              lib$free_vm_page(&np, &pg) == SS$_NORMAL, "LIB$GET_VM_PAGE / FREE_VM_PAGE");
    }
}

/* ================================================================== */
static unsigned int sum_cb(char *e, const int *sub, void *arg)
{
    (void) sub;
    *(long *) arg += *(int *) e;
    return SS$_NORMAL;
}

/* a callback that gives up: it counts its calls in arg[0] and fails at the
 * call number arg[1] */
static unsigned int stop_cb(char *e, const int *sub, void *arg)
{
    int *count = (int *) arg;
    (void) e;
    (void) sub;
    count[0]++;
    return count[0] == count[1] ? SS$_BADPARAM : SS$_NORMAL;
}

static void test_arrays(void)
{
    int data[3][5], i, j, *e;
    int lb[2] = { 1, 0 }, ub[2] = { 3, 4 }, sub[2];
    DSC$DESCRIPTOR_A_TYPE(2) a, col;
    DSC$DESCRIPTOR_A_TYPE(1) rev;
    struct dsc$descriptor_a *dyn = NULL;
    char *addr;
    uint64_t cnt;
    long sum = 0;
    unsigned int zid = 0;

    printf("== descriptors: CLASS_A / CLASS_NCA arrays\n");
    for (i = 0; i < 3; i++)
        for (j = 0; j < 5; j++) data[i][j] = (i + 1) * 10 + j;
    CHECK(vrt$array_init(&a, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, (char *) data, 2,
                         lb, ub, 0) == SS$_NORMAL, "init A(1:3, 0:4) row-major");
    CHECK(a.dsc$l_arsize == 60 && a.dsc$l_m[0] == 3 && a.dsc$l_m[1] == 5 &&
          a.dsc$b_aflags.dsc$v_fl_coeff && a.dsc$b_aflags.dsc$v_fl_bounds,
          "arsize, multipliers, flags");
    sub[0] = 2; sub[1] = 3;
    vrt$array_elem(&a, sub, &addr);
    CHECK(*(int *) addr == 23, "A(2,3) == 23");
    sub[0] = 4;
    CHECK(vrt$array_elem(&a, sub, &addr) == SS$_BADPARAM, "subscript out of bounds");
    vrt$array_iterate(&a, sum_cb, &sum);
    CHECK(sum == 3 * (10 + 11 + 12 + 13 + 14) + 5 * 30, "iterate over all elements");
    {
        /* the callback's failure ends the walk and is its result: no element
         * behind that one is visited, and the status is not turned into
         * success */
        int calls[2] = { 0, 7 }, all[2] = { 0, 0 };
        CHECK(vrt$array_iterate(&a, stop_cb, calls) == SS$_BADPARAM && calls[0] == 7,
              "iterate: the callback's failure ends the walk and is the result");
        CHECK(vrt$array_iterate(&a, stop_cb, all) == SS$_NORMAL && all[0] == 15,
              "iterate: SS$_NORMAL after the last element, each visited once");
    }
    {
        /* packed decimal: the length is in digits, and an element of 5
         * digits takes 3 bytes - two digits a byte, and the sign */
        DSC$DESCRIPTOR_A_TYPE(1) pk;
        char packed[4 * 3];
        int plb[1] = { 1 }, pub[1] = { 4 }, second[1] = { 2 };
        char *at = NULL;
        CHECK(vrt$array_init(&pk, DSC$K_CLASS_A, DSC$K_DTYPE_P, 5, packed, 1, plb, pub, 0) == SS$_NORMAL &&
              pk.dsc$l_arsize == 12 && vrt$array_elem(&pk, second, &at) == SS$_NORMAL && at == packed + 3,
              "packed decimal: an element of 5 digits is 3 bytes");
    }

    /* column 3 of the row-major array: non-contiguous */
    {
        int lo[2] = { 1, 3 }, hi[2] = { 3, 3 };
        CHECK(vrt$array_section(&col, &a, lo, hi, NULL) == SS$_NORMAL &&
              col.dsc$b_class == DSC$K_CLASS_NCA && col.dsc$l_m[0] == 20,
              "section A(1:3, 3) -> NCA with stride 20 bytes");
        sub[0] = 2; sub[1] = 3;
        vrt$array_elem(&col, sub, &addr);
        CHECK(*(int *) addr == 23, "NCA element (2,3) == 23");
    }
    /* row 2 reversed */
    {
        int alb[1] = { 0 }, aub[1] = { 14 }, lo[1] = { 9 }, hi[1] = { 5 }, st[1] = { -1 };
        DSC$DESCRIPTOR_A_TYPE(1) flat;
        vrt$array_init(&flat, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, (char *) data, 1,
                       alb, aub, 0);
        vrt$array_section(&rev, &flat, lo, hi, st);
        vrt$array_count(&rev, &cnt);
        sub[0] = 9;
        vrt$array_elem(&rev, sub, &addr);
        e = (int *) addr;
        sub[0] = 13;
        vrt$array_elem(&rev, sub, &addr);
        CHECK(cnt == 5 && *e == 24 && *(int *) addr == 20 && rev.dsc$l_m[0] == -4,
              "reversed section (negative stride)");
    }
    /* copy NCA -> new contiguous array in a zone */
    {
        int clb[1] = { 1 }, cub[1] = { 3 };
        int lo[2] = { 1, 3 }, hi[2] = { 3, 3 };
        vrt$array_section(&col, &a, lo, hi, NULL);
        CHECK(vrt$array_alloc(&zid, DSC$K_DTYPE_L, 4, 1, clb, cub, 0, &dyn) == SS$_NORMAL,
              "VRT$ARRAY_ALLOC in default zone");
        {
            DSC$DESCRIPTOR_A_TYPE(2) view;
            int vlb[2] = { 1, 1 }, vub[2] = { 3, 1 };
            vrt$array_init(&view, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, dyn->dsc$a_pointer,
                           2, vlb, vub, 0);
            CHECK(vrt$array_copy(&view, &col) == SS$_NORMAL, "VRT$ARRAY_COPY NCA -> A");
        }
        e = (int *) dyn->dsc$a_pointer;
        CHECK(e[0] == 13 && e[1] == 23 && e[2] == 33, "copied column 13/23/33");
        CHECK(vrt$array_free(&zid, dyn) == SS$_NORMAL, "VRT$ARRAY_FREE");
    }
    /* overlapping sections: A(2:10) = A(1:9) is an array assignment */
    {
        int v[10], k, ok = 1, alb[1] = { 1 }, aub[1] = { 10 };
        int lo1[1] = { 1 }, hi1[1] = { 9 }, lo2[1] = { 2 }, hi2[1] = { 10 };
        DSC$DESCRIPTOR_A_TYPE(1) all, s1, s2;
        for (k = 0; k < 10; k++) v[k] = k + 1;
        vrt$array_init(&all, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, (char *) v, 1, alb, aub, 0);
        vrt$array_section(&s1, &all, lo1, hi1, NULL);
        vrt$array_section(&s2, &all, lo2, hi2, NULL);
        CHECK(vrt$array_copy(&s2, &s1) == SS$_NORMAL, "VRT$ARRAY_COPY of overlapping sections");
        for (k = 1; k < 10; k++) if (v[k] != k) ok = 0;
        CHECK(ok && v[0] == 1, "result as if the source were read first (1,1,2,...,9)");
        {
            int blb[1] = { INT_MIN }, bub[1] = { INT_MAX };
            CHECK(vrt$array_init(&all, DSC$K_CLASS_A, DSC$K_DTYPE_B, 1, (char *) v, 1,
                                 blb, bub, 0) == SS$_BADPARAM,
                  "bounds INT_MIN..INT_MAX refused, no integer overflow");
        }
    }
    /* column-major (FORTRAN order) */
    {
        DSC$DESCRIPTOR_A_TYPE(2) f;
        int flb[2] = { 1, 1 }, fub[2] = { 2, 3 }, fd[6] = { 11, 21, 12, 22, 13, 23 };
        vrt$array_init(&f, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, (char *) fd, 2, flb, fub, 1);
        sub[0] = 2; sub[1] = 3;
        vrt$array_elem(&f, sub, &addr);
        CHECK(*(int *) addr == 23 && f.dsc$b_aflags.dsc$v_fl_column, "column-major A(2,3)");
    }
}

/* ================================================================== */
static int overrun_ends(int how);       /* below, with the other children */

static void test_str(void)
{
    char sbuf[8];
    struct { unsigned short len; char body[10]; } vs;
    struct dsc$descriptor s = { sizeof sbuf, DSC$K_DTYPE_T, DSC$K_CLASS_S, sbuf };
    struct dsc$descriptor v = { 10, DSC$K_DTYPE_T, DSC$K_CLASS_VS, (char *) &vs };
    $DESCRIPTOR_D(d);
    $DESCRIPTOR_D(d2);
    $DESCRIPTOR(hello, "Hello");
    $DESCRIPTOR(world, ", World");
    $DESCRIPTOR(accented, "fa\xe7" "ade z\xfc" "rich");
    $DESCRIPTOR(pad, "abc   \t ");
    $DESCRIPTOR(csv, "A,B,,D");
    $DESCRIPTOR(comma, ",");
    $DESCRIPTOR(pat, "S*P%CK");
    $DESCRIPTOR(name, "SYSPACK");
    $DESCRIPTOR(abc, "abc");
    $DESCRIPTOR(abcx, "abc  ");
    unsigned short tl;
    int pos, n;
    unsigned int z = 0;
    uint64_t before, after;

    printf("== STR$ on descriptors (S, D, VS)\n");
    CHECK(str$copy_dx(&s, &hello) == SS$_NORMAL && memcmp(sbuf, "Hello   ", 8) == 0,
          "COPY_DX into CLASS_S pads with blanks");
    CHECK(str$copy_dx(&s, &accented) == STR$_TRU, "CLASS_S truncation -> STR$_TRU");
    CHECK(str$copy_dx(&d, &hello) == SS$_NORMAL && d.dsc$w_length == 5 &&
          memcmp(d.dsc$a_pointer, "Hello", 5) == 0, "COPY_DX into CLASS_D allocates");
    CHECK(str$append(&d, &world) == SS$_NORMAL && d.dsc$w_length == 12 &&
          memcmp(d.dsc$a_pointer, "Hello, World", 12) == 0, "APPEND");
    CHECK(str$prefix(&d, &hello) == SS$_NORMAL && d.dsc$w_length == 17, "PREFIX");
    CHECK(str$concat(&d2, &hello, &world, &hello, NULL) == SS$_NORMAL &&
          d2.dsc$w_length == 17, "CONCAT (NULL-terminated list)");
    CHECK(str$copy_dx(&v, &world) == SS$_NORMAL && vs.len == 7, "COPY_DX into CLASS_VS");
    CHECK(str$append(&v, &world) == STR$_TRU && vs.len == 10, "VS truncation at maximum");
    n = 3;
    str$left(&d2, &hello, &n);
    CHECK(d2.dsc$w_length == 3 && memcmp(d2.dsc$a_pointer, "Hel", 3) == 0, "LEFT");
    n = 4;
    str$right(&d2, &hello, &n);
    CHECK(d2.dsc$w_length == 2 && memcmp(d2.dsc$a_pointer, "lo", 2) == 0, "RIGHT");
    {
        int st = 2, en = 99;
        CHECK(str$pos_extr(&d2, &hello, &st, &en) == STR$_ILLSTRPOS &&
              d2.dsc$w_length == 4, "POS_EXTR clamps, STR$_ILLSTRPOS");
    }
    pos = str$position(&d, &world, NULL);
    CHECK(pos == 11, "POSITION");
    str$upcase(&d2, &accented);
    CHECK(d2.dsc$w_length == 13 &&
          memcmp(d2.dsc$a_pointer, "FA\xc7" "ADE Z\xdc" "RICH", 13) == 0,
          "UPCASE incl. accented letters (c cedilla, u diaeresis)");
    {
        struct dsc$descriptor mcs = { 4, DSC$K_DTYPE_T, DSC$K_CLASS_S, "\xf7\xf0\xfe\xfd" };
        str$upcase(&d2, &mcs);
        CHECK(memcmp(d2.dsc$a_pointer, "\xd7\xf0\xfe\xdd", 4) == 0,
              "UPCASE follows the DEC Multinational Character Set (oe, reserved, y)");
    }
    str$trim(&d2, &pad, &tl);
    CHECK(tl == 3, "TRIM blanks and tabs");
    CHECK(str$compare(&abc, &abcx) == 0 && str$compare_eql(&abc, &abcx) == 1,
          "COMPARE (blank padded) vs COMPARE_EQL");
    n = 2;
    str$element(&d2, &n, &comma, &csv);
    CHECK(d2.dsc$w_length == 0, "ELEMENT 2 (empty field)");
    n = 3;
    str$element(&d2, &n, &comma, &csv);
    CHECK(d2.dsc$w_length == 1 && d2.dsc$a_pointer[0] == 'D', "ELEMENT 3");
    n = 5;
    CHECK(str$element(&d2, &n, &comma, &csv) == STR$_NOELEM, "ELEMENT beyond -> STR$_NOELEM");
    CHECK(str$match_wild(&name, &pat) == STR$_MATCH, "MATCH_WILD * and %");
    {
        int st = 2, en = 3;
        $DESCRIPTOR(rep, "ipp");
        str$replace(&d2, &hello, &st, &en, &rep);
        CHECK(d2.dsc$w_length == 6 && memcmp(d2.dsc$a_pointer, "Hipplo", 6) == 0, "REPLACE");
    }
    {
        char c = '*';
        n = 4;
        str$dupl_char(&d2, &n, &c);
        CHECK(d2.dsc$w_length == 4 && memcmp(d2.dsc$a_pointer, "****", 4) == 0, "DUPL_CHAR");
    }
    {
        $DESCRIPTOR(tr, "xy");
        $DESCRIPTOR(m, "lo");
        str$translate(&d2, &hello, &tr, &m);
        CHECK(memcmp(d2.dsc$a_pointer, "Hexxy", 5) == 0, "TRANSLATE");
    }
    {
        unsigned short len;
        char *ptr;
        CHECK(str$analyze_sdesc(&v, &len, &ptr) == SS$_NORMAL && len == 10 &&
              ptr == vs.body, "ANALYZE_SDESC on CLASS_VS");
    }
    /* dynamic strings return their memory to STR$STRING_ZONE */
    {
        unsigned int ctx = 0, id;
        char show[SHOWBUF];
        while (lib$find_vm_zone(&ctx, &id) == SS$_NORMAL) {
            show[0] = 0;
            lib$show_vm_zone(&id, (int[]) { 0 }, collect_line, show);
            if (strstr(show, "STR$STRING_ZONE")) z = id;
        }
    }
    vrt$zone_stats(&z, NULL, &before, NULL);
    str$free1_dx(&d);
    str$free1_dx(&d2);
    vrt$zone_stats(&z, NULL, &after, NULL);
    CHECK(z && after < before && d.dsc$a_pointer == NULL, "FREE1_DX releases zone memory");
    CHECK(vrt$zone_check_nx(&z) == SS$_NORMAL, "STR$STRING_ZONE is NX");
    /* An overrun of a dynamic string by one byte is found by its trailer -
     * and is a program error: the process ends there, with the report of
     * LIB$_BADTAGVAL (vrt$routines.h, "program errors"). In a child each. */
    CHECK(overrun_ends(0), "STR$ checks header/trailer of dynamic strings: an overrun ends the process (BADTAGVAL)");
    CHECK(overrun_ends(1), "STR$FREE1_DX does not free a damaged string: the process ends (BADTAGVAL)");
}

/*
 * A descriptor that is no string STR$ reads is a program error, and ends
 * the process with a report (vrt$routines.h, "program errors"; the OpenVMS
 * manual signals STR$_ILLSTRCLA). It matters most for the STR$ routines
 * that return a value - none of them has a condition value it returns -
 * which must not come back with an answer: 0 from a comparison would say
 * "equal". Each call therefore runs in a child, which has to end by abort.
 * (vrt_mem_test.c, test_program_errors, checks the report of every kind.)
 *
 * which: 0 STR$COMPARE, 1 STR$CASE_BLIND_COMPARE, 2 STR$COMPARE_EQL,
 * 3 STR$POSITION, 4 STR$FIND_FIRST_IN_SET, 5 STR$FIND_FIRST_NOT_IN_SET;
 * the string that cannot be read is the first argument (second == 0) or
 * the second.
 */
static int signalled(int which, const struct dsc$descriptor *unreadable, int second)
{
    static const $DESCRIPTOR(good, "abc");
    const struct dsc$descriptor *a = second ? &good : unreadable, *b = second ? unreadable : &good;
    pid_t pid;
    int status = 0;
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        struct rlimit none;                 /* no core file for an end that is the test's own */
        none.rlim_cur = 0;
        none.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &none);
        /* the report goes to stderr; it is expected here */
        if (!freopen("/dev/null", "w", stderr)) _exit(4);
        switch (which) {
        case 0: (void) str$compare(a, b); break;
        case 1: (void) str$case_blind_compare(a, b); break;
        case 2: (void) str$compare_eql(a, b); break;
        case 3: (void) str$position(a, b, NULL); break;
        case 4: (void) str$find_first_in_set(a, b); break;
        default: (void) str$find_first_not_in_set(a, b); break;
        }
        _exit(0);                               /* it answered: the test fails */
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return 0;
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

static void test_str_signals(void)
{
    static const char *const name[] = { "COMPARE", "CASE_BLIND_COMPARE", "COMPARE_EQL", "POSITION",
                                        "FIND_FIRST_IN_SET", "FIND_FIRST_NOT_IN_SET" };
    struct dsc$descriptor bad = { 3, DSC$K_DTYPE_T, 99, "abc" };            /* no such class */
    struct dsc$descriptor fake = { 3, DSC$K_DTYPE_T, DSC$K_CLASS_D, "abc" }; /* class D, not STR$'s block */
    char text[160];
    int which;
    printf("== STR$: a descriptor that is no string ends the process\n");
    for (which = 0; which < 6; which++) {
        snprintf(text, sizeof text, "%s: a class STR$ does not know ends the process, as first and as second string",
                 name[which]);
        CHECK(signalled(which, &bad, 0) && signalled(which, &bad, 1), text);
        snprintf(text, sizeof text, "%s: a dynamic string whose block is not STR$'s ends the process", name[which]);
        CHECK(signalled(which, &fake, 0) && signalled(which, &fake, 1), text);
    }
    CHECK(signalled(0, NULL, 0), "COMPARE: no descriptor at all ends the process");
}

/* A dynamic string overrun by one byte, then STR$APPEND (how 0) or
 * STR$FREE1_DX (how 1), in a child: 1 if the child ended by abort and its
 * report names the damage and the routine. XOR so that the byte always
 * changes (a fixed value matches the keyed trailer 1 run in 256). */
static int overrun_ends(int how)
{
    static const char *const k_want[2] = {
        "%LIB-F-BADTAGVAL, bad tag value - STR$APPEND: a dynamic string whose block is damaged",
        "%LIB-F-BADTAGVAL, bad tag value - STR$FREE1_DX: a dynamic string whose block is damaged",
    };
    int fds[2], status = 0;
    char report[4096];
    size_t n = 0;
    ssize_t got = 1;
    pid_t pid;
    fflush(stdout);
    if (pipe(fds) != 0) return 0;
    pid = fork();
    if (pid == 0) {
        $DESCRIPTOR_D(dd);
        $DESCRIPTOR(hello, "Hello");
        $DESCRIPTOR(world, ", World");
        struct rlimit none;                 /* no core file for an end that is the test's own */
        none.rlim_cur = 0;
        none.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &none);
        close(fds[0]);
        dup2(fds[1], 2);
        close(fds[1]);
        str$copy_dx(&dd, &hello);
        dd.dsc$a_pointer[5] = (char) (dd.dsc$a_pointer[5] ^ 0x5A);
        if (how == 0) str$append(&dd, &world);
        else str$free1_dx(&dd);
        _exit(0);                                          /* it went on: the test fails */
    }
    close(fds[1]);
    while (got > 0 && n + 1 < sizeof report) {
        got = read(fds[0], report + n, sizeof report - 1 - n);
        if (got > 0) n += (size_t) got;
    }
    report[n] = 0;
    close(fds[0]);
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return 0;
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && strstr(report, k_want[how]) != NULL;
}

/* ================================================================== */
/* What VMSRT says, it puts together itself - no printf, no stream of the
 * C library, no getenv, no sscanf. The oracle of the tests below is the C
 * library's own snprintf with format strings for the same lines (addresses
 * in upper case): the test may call it, the library may not. */

static int line_is(const vrt$$line *l, const char *want)
{
    size_t k = strlen(want);
    return l->n == k && memcmp(l->b, want, k) == 0;
}

/* line number n (0 = first) of the collected output, without its end */
static const char *nth_line(const char *buf, int n, char *out, size_t len)
{
    const char *p = buf, *e;
    size_t k;
    while (n-- > 0 && p) {
        p = strchr(p, '\n');
        if (p) p++;
    }
    out[0] = 0;
    if (!p || !*p) return out;
    e = strchr(p, '\n');
    k = e ? (size_t) (e - p) : strlen(p);
    if (k >= len) k = len - 1;
    memcpy(out, p, k);
    out[k] = 0;
    return out;
}

/* the first line of the collected output that begins with prefix */
static const char *line_with(const char *buf, const char *prefix, char *out, size_t len)
{
    int i;
    for (i = 0; i < 400; i++) {
        nth_line(buf, i, out, len);
        if (!out[0]) break;
        if (strncmp(out, prefix, strlen(prefix)) == 0) return out;
    }
    out[0] = 0;
    return out;
}

/* an action routine that refuses the line number g_refuse_at */
static unsigned int g_refuse_at, g_lines_seen;
static unsigned int refuse_line(struct dsc$descriptor *d, void *arg)
{
    (void) d;
    (void) arg;
    return ++g_lines_seen == g_refuse_at ? LIB$_INVARG : SS$_NORMAL;
}

/* the child of naming_child_ok: a fresh process, so that the naming is
 * probed with the environment it was started with. want: "memfd" - the
 * zone's memory is a memory file of its name; "none" - it has no name;
 * "any" - whatever the kernel offers. 0 = as wanted. */
static int naming_child(const char *want)
{
    $DESCRIPTOR(name, "NAMING$TEST");
    unsigned int z = 0;
    int alg = LIB$K_VM_FIRST_FIT, n = 100, found = 0;
    void *p = NULL;
    char line[512];
    FILE *f;
    if (lib$create_vm_zone(&z, &alg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &name, NULL, NULL)
        != SS$_NORMAL || lib$get_vm(&n, &p, &z) != SS$_NORMAL) return 2;
    if (vrt$zone_check_nx(&z) != SS$_NORMAL) return 3;
    f = fopen("/proc/self/maps", "r");
    if (!f) return 4;
    while (!found && fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && (unsigned long) p >= lo && (unsigned long) p < hi) found = 1;
    }
    fclose(f);
    if (!found) return 5;
    if (!strcmp(want, "memfd")) return strstr(line, "/memfd:VMS:NAMING_TEST") ? 0 : 1;
    if (!strcmp(want, "none")) return strstr(line, "VMS:") ? 1 : 0;
    return 0;
}

/* runs this program again as naming_child with exactly the environment env
 * (and the sanitizer's options, where the parent has them) */
static int naming_child_ok(const char *want, const char *const *env)
{
    char *argv[4], *envp[8], asan[512];
    const char *a = getenv("ASAN_OPTIONS");
    int n = 0, status = 0;
    pid_t pid;
    while (env[n] && n < 6) {
        envp[n] = (char *) env[n];
        n++;
    }
    if (a) {
        snprintf(asan, sizeof asan, "ASAN_OPTIONS=%s", a);
        envp[n++] = asan;
    }
    envp[n] = NULL;
    argv[0] = (char *) "vrt_test";
    argv[1] = (char *) "--naming-child";
    argv[2] = (char *) want;
    argv[3] = NULL;
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        execve("/proc/self/exe", argv, envp);
        _exit(9);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return 0;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* a block overrun in a zone made under VRT_VM_CHECK=abort, in a child: 1
 * if the child ended by abort and its one line on stderr is the message,
 * with the address of the block the caller holds */
static int abort_child_ok(void)
{
    int fds[2], status = 0;
    char report[1024], want[256];
    unsigned long addr = 0;
    size_t n = 0;
    ssize_t got = 1;
    pid_t pid;
    fflush(stdout);
    if (pipe(fds) != 0) return 0;
    pid = fork();
    if (pid == 0) {
        $DESCRIPTOR(name, "ABORT$ZONE");
        unsigned int z = 0;
        int alg = LIB$K_VM_FIRST_FIT, k = 40;
        void *x = NULL;
        struct rlimit none;                 /* no core file for an end that is the test's own */
        none.rlim_cur = 0;
        none.rlim_max = 0;
        setrlimit(RLIMIT_CORE, &none);
        close(fds[0]);
        dup2(fds[1], 2);
        close(fds[1]);
        setenv("VRT_VM_CHECK", "abort", 1);
        lib$create_vm_zone(&z, &alg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &name, NULL, NULL);
        lib$get_vm(&k, &x, &z);
        ((char *) x)[40] ^= 0x5A;                          /* one byte behind the block */
        lib$free_vm(&k, &x, &z);
        _exit(0);                                          /* it went on: the test fails */
    }
    close(fds[1]);
    while (got > 0 && n + 1 < sizeof report) {
        got = read(fds[0], report + n, sizeof report - 1 - n);
        if (got > 0) n += (size_t) got;
    }
    report[n] = 0;
    close(fds[0]);
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return 0;
    if (sscanf(report, "%%VRT-F-BADTAGVAL, zone \"ABORT$ZONE\": trailer of block 0x%lX damaged", &addr) != 1) return 0;
    snprintf(want, sizeof want, "%%VRT-F-BADTAGVAL, zone \"ABORT$ZONE\": trailer of block 0x%lX damaged\n", addr);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && strcmp(report, want) == 0 && addr != 0;
}

static void test_lines(void)
{
    vrt$$line l;
    char show[SHOWBUF], line[512], want[512];
    unsigned int z = 0, zq = 0, zn = 0, zf = 0, zx = 0, st;
    int alg = LIB$K_VM_FIRST_FIT, arg = -5, n = 100, i, fds[2];
    unsigned int flags = LIB$M_VM_GET_FILL0 | LIB$M_VM_FREE_FILL0, ext = 8;
    uint64_t mapped, inuse, blocks;
    void *p = NULL, *q = NULL;
    $DESCRIPTOR(name, "SHOW$LINES");

    printf("== what VMSRT says, it puts together itself\n");

    /* ---- the line: text, numbers, its end ---- */
    l.n = 0;
    vrt$$line_text(&l, "a");
    vrt$$line_num(&l, 0, 10);
    CHECK(line_is(&l, "a0"), "a line: text, and 0 in decimal");
    l.n = 0;
    vrt$$line_num(&l, 18446744073709551615ULL, 10);
    CHECK(line_is(&l, "18446744073709551615"), "the largest 64-bit number in decimal");
    l.n = 0;
    vrt$$line_num(&l, 0, 16);
    vrt$$line_text(&l, " ");
    vrt$$line_num(&l, 0xDEADBEEFCAFEF00DULL, 16);
    CHECK(line_is(&l, "0x0 0xDEADBEEFCAFEF00D"), "hexadecimal: 0x, upper case, no leading zeros");
    l.n = 0;
    vrt$$line_hex(&l, 0xA, 2);
    vrt$$line_text(&l, " ");
    vrt$$line_hex(&l, 0x1234, 2);
    vrt$$line_text(&l, " ");
    vrt$$line_hex(&l, 0, 0);
    CHECK(line_is(&l, "0A 1234 0"), "hexadecimal digits alone: at least as many as asked for, at least one");
    l.n = 0;
    vrt$$line_hex(&l, 1, 100);
    CHECK(line_is(&l, "000000000000000000000001"), "more digits asked for than there is room: as many as a number can have");
    l.n = 0;
    for (i = 0; i < 40; i++) vrt$$line_text(&l, "0123456789");
    CHECK(l.n == sizeof l.b, "a line that is too long is cut at its size");
    vrt$$line_num(&l, 12345, 10);
    vrt$$line_hex(&l, 0xFF, 2);
    vrt$$line_text(&l, "more");
    CHECK(l.n == sizeof l.b && l.b[sizeof l.b - 1] == '3', "... and nothing is written behind it");
    if (pipe(fds) == 0) {
        char back[32];
        ssize_t got;
        l.n = 0;
        vrt$$line_text(&l, "to the pipe");
        vrt$$line_write(&l, fds[1]);
        close(fds[1]);
        got = read(fds[0], back, sizeof back);
        close(fds[0]);
        CHECK(got == 12 && memcmp(back, "to the pipe\n", 12) == 0, "a line is written with its line end, and nothing else");
    }
    vrt$$line_write(&l, -1);
    CHECK(1, "a line to a descriptor that is none: the call returns");

    /* ---- LIB$SHOW_VM_ZONE, line by line ---- */
    st = lib$create_vm_zone(&z, &alg, &arg, &flags, &ext, NULL, NULL, NULL, NULL, NULL, &name, NULL, NULL);
    CHECK(st == SS$_NORMAL, "a zone: first fit with argument -5, two fill flags, 8 pagelets");
    lib$get_vm(&n, &p, &z);
    vrt$zone_stats(&z, &mapped, &inuse, &blocks);
    show[0] = 0;
    CHECK(lib$show_vm_zone(&z, (int[]) { 1 }, collect_line, show) == SS$_NORMAL, "LIB$SHOW_VM_ZONE, detail 1");
    snprintf(want, sizeof want, "Zone Id = %u, Zone name = \"%s\" (kernel name %s)", z, "SHOW$LINES", "VMS:SHOW_LINES");
    CHECK(!strcmp(nth_line(show, 0, line, sizeof line), want), "line 1: id, name, kernel name");
    snprintf(want, sizeof want, "  Algorithm = LIB$K_VM_%s (argument %d), flags = %%X%02X, alignment = %zu",
             "FIRST_FIT", -5, flags, (size_t) 16);
    CHECK(!strcmp(nth_line(show, 1, line, sizeof line), want), "line 2: algorithm, a negative argument, flags as %X0A, alignment");
    snprintf(want, sizeof want, "  Extend = %zu pagelets, initial = %zu, page limit = %zu, protection = RW, no execute",
             (size_t) 8, (size_t) 0, (size_t) 0);
    CHECK(!strcmp(nth_line(show, 2, line, sizeof line), want), "line 3: the sizes in pagelets");
    snprintf(want, sizeof want, "  Bytes mapped = %llu, in use = %llu in %llu blocks, gets = %llu, frees = %llu",
             (unsigned long long) mapped, (unsigned long long) inuse, (unsigned long long) blocks, 1ULL, 0ULL);
    CHECK(!strcmp(nth_line(show, 3, line, sizeof line), want), "line 4: bytes and blocks as VRT$ZONE_STATS has them");
    {
        size_t hdr = 0;
        int trailer = 0;
        unsigned long long bad = 99;
        nth_line(show, 4, line, sizeof line);
        i = sscanf(line, "  Block header %zu bytes, trailer %d bytes, damaged blocks detected = %llu", &hdr, &trailer, &bad);
        snprintf(want, sizeof want, "  Block header %zu bytes, trailer %d bytes, damaged blocks detected = %llu", hdr, trailer, bad);
        CHECK(i == 3 && !strcmp(line, want) && hdr >= 16 && trailer == 16 && bad == 0, "line 5: header, trailer, no damage");
    }
    CHECK(nth_line(show, 5, line, sizeof line)[0] == 0, "detail 1 of a sound zone is these five lines");
    show[0] = 0;
    lib$show_vm_zone(&z, (int[]) { 0 }, collect_line, show);
    CHECK(nth_line(show, 0, line, sizeof line)[0] == 'Z' && nth_line(show, 1, line, sizeof line)[0] == 0,
          "detail 0 is the first line alone");
    {
        unsigned long a = 0;
        size_t len = 0;
        show[0] = 0;
        lib$show_vm_zone(&z, (int[]) { 2 }, collect_line, show);
        line_with(show, "  Area ", line, sizeof line);
        i = sscanf(line, "  Area 0x%lX, %zu bytes + guard page", &a, &len);
        snprintf(want, sizeof want, "  Area 0x%lX, %zu bytes + guard page", a, len);
        CHECK(i == 2 && !strcmp(line, want) && a != 0 && a % (unsigned long) sysconf(_SC_PAGESIZE) == 0
              && len == mapped, "detail 2: the area, its address in upper-case hexadecimal, its length");
    }
    {
        unsigned long a = 0;
        size_t len = 0;
        lib$get_vm(&n, &q, &z);
        lib$free_vm(&n, &p, &z);              /* a free block in front of one in use */
        show[0] = 0;
        lib$show_vm_zone(&z, (int[]) { 3 }, collect_line, show);
        line_with(show, "  Free block ", line, sizeof line);
        i = sscanf(line, "  Free block 0x%lX, %zu bytes", &a, &len);
        snprintf(want, sizeof want, "  Free block 0x%lX, %zu bytes", a, len);
        CHECK(i == 2 && !strcmp(line, want) && a != 0 && len >= (size_t) n, "detail 3: a free block, address and size");
        ((char *) q)[n] ^= 0x5A;              /* one byte behind the block in use */
        show[0] = 0;
        lib$show_vm_zone(&z, (int[]) { 1 }, collect_line, show);
        snprintf(want, sizeof want, "  DAMAGED block 0x%lX: trailer overwritten", (unsigned long) q);
        CHECK(!strcmp(line_with(show, "  DAMAGED block ", line, sizeof line), want),
              "a damaged block: the address the caller holds, and what was overwritten");
        ((char *) q)[n] ^= 0x5A;
        lib$free_vm(&n, &q, &z);
    }
    {
        int qalg = LIB$K_VM_QUICK_FIT, qarg = 8, small = 24, list = -1;
        size_t bs = 0;
        unsigned long long cnt = 0;
        void *s = NULL;
        lib$create_vm_zone(&zq, &qalg, &qarg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        lib$get_vm(&small, &s, &zq);
        lib$free_vm(&small, &s, &zq);
        show[0] = 0;
        lib$show_vm_zone(&zq, (int[]) { 3 }, collect_line, show);
        line_with(show, "  Lookaside list ", line, sizeof line);
        i = sscanf(line, "  Lookaside list %d: block size %zu, %llu blocks", &list, &bs, &cnt);
        snprintf(want, sizeof want, "  Lookaside list %d: block size %zu, %llu blocks", list, bs, cnt);
        CHECK(i == 3 && !strcmp(line, want) && list >= 0 && bs >= (size_t) small && cnt == 1,
              "detail 3: a lookaside list with the one block that was freed");
        /* that zone was made without a name: it is called by its number */
        snprintf(want, sizeof want, "Zone Id = %u, Zone name = \"ZONE_%u\" (kernel name VMS:ZONE_%u)", zq, zq, zq);
        CHECK(!strcmp(nth_line(show, 0, line, sizeof line), want), "a zone without a name is ZONE_<its number>");
    }

    /* ---- the action routine's answer ---- */
    g_refuse_at = 2;
    g_lines_seen = 0;
    CHECK(lib$show_vm_zone(&z, (int[]) { 3 }, refuse_line, NULL) == LIB$_INVARG && g_lines_seen == 2,
          "an action routine that refuses the second line: its status is returned, and it is given no third");
    g_refuse_at = 0;
    g_lines_seen = 0;
    CHECK(lib$show_vm_zone(&z, (int[]) { 1 }, refuse_line, NULL) == SS$_NORMAL && g_lines_seen == 5,
          "one that takes every line: SS$_NORMAL, five lines");

    /* ---- without an action routine: the standard output, by the system call ---- */
    fflush(stdout);
    if (pipe(fds) == 0) {
        char back[512];
        ssize_t got = 0;
        int status = 0;
        pid_t pid = fork();
        if (pid == 0) {
            close(fds[0]);
            dup2(fds[1], 1);
            close(fds[1]);
            _exit(lib$show_vm_zone(&z, (int[]) { 0 }, NULL, NULL) == SS$_NORMAL ? 0 : 1);
        }
        close(fds[1]);
        if (pid > 0) {
            got = read(fds[0], back, sizeof back - 1);
            waitpid(pid, &status, 0);
        }
        close(fds[0]);
        if (got < 0) got = 0;
        back[got] = 0;
        snprintf(want, sizeof want, "Zone Id = %u, Zone name = \"SHOW$LINES\" (kernel name VMS:SHOW_LINES)\n", z);
        CHECK(pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && !strcmp(back, want),
              "without an action routine the line is on the standard output, with its line end");
    }

    /* ---- the environment, read without getenv ---- */
    {
        $DESCRIPTOR(fname, "FULL$CHECK");
        $DESCRIPTOR(xname, "NOT$FULL");
        setenv("VRT_VM_CHECK", "full", 1);
        lib$create_vm_zone(&zf, &alg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &fname, NULL, NULL);
        unsetenv("VRT_VM_CHECK");
        show[0] = 0;
        lib$show_vm_zone(&zf, (int[]) { 1 }, collect_line, show);
        nth_line(show, 4, line, sizeof line);
        CHECK(strlen(line) > 27 && !strcmp(line + strlen(line) - 27, " (full check on every call)"),
              "VRT_VM_CHECK=full is found in the environment");
        /* names that only begin or end like it are other variables */
        setenv("VRT_VM_CHECK_X", "full", 1);
        setenv("XVRT_VM_CHECK", "full", 1);
        setenv("VRT_VM_CHEC", "full", 1);
        lib$create_vm_zone(&zx, &alg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &xname, NULL, NULL);
        unsetenv("VRT_VM_CHECK_X");
        unsetenv("XVRT_VM_CHECK");
        unsetenv("VRT_VM_CHEC");
        show[0] = 0;
        lib$show_vm_zone(&zx, (int[]) { 1 }, collect_line, show);
        CHECK(!strstr(nth_line(show, 4, line, sizeof line), "full check"),
              "a variable whose name only begins or ends like it is not taken for it");
    }
    CHECK(abort_child_ok(), "VRT_VM_CHECK=abort: an overrun ends the process, with one line that names zone and block");
    {
        static const char *const e_memfd[] = { "VRT_ZONE_NAMING=memfd", NULL };
        static const char *const e_none[] = { "VRT_ZONE_NAMING=none", NULL };
        static const char *const e_empty[] = { NULL };
        static const char *const e_near[] = { "VRT_ZONE_NAMING_X=none", "XVRT_ZONE_NAMING=none", "VRT_ZONE_NAMIN=none",
                                              "VRT_ZONE_NAMING=memfd", NULL };
        static const char *const e_first[] = { "VRT_ZONE_NAMING=memfd", "VRT_ZONE_NAMING=none", NULL };
        CHECK(naming_child_ok("memfd", e_memfd), "VRT_ZONE_NAMING=memfd in a new process: the zone is a memory file of its name");
        CHECK(naming_child_ok("none", e_none), "VRT_ZONE_NAMING=none: the zone's memory has no name, and still passes its check");
        CHECK(naming_child_ok("any", e_empty), "a process without that variable (or with no environment at all) names as the kernel allows");
        CHECK(naming_child_ok("memfd", e_near), "the variable is found among others with names like it");
        CHECK(naming_child_ok("memfd", e_first), "of two entries of the name the first one counts, as with getenv");
    }

    /* ---- the kernel's table, when it is longer than one read ---- */
    {
        enum { PAGES = 400 };
        static void *m[PAGES];
        long ps = sysconf(_SC_PAGESIZE);
        size_t total = 0;
        FILE *f = fopen("/proc/self/maps", "r");
        $DESCRIPTOR(lname, "LATE$IN$TABLE");
        unsigned int zl = 0;
        /* single pages of alternating protection do not merge: each is a
         * line of the table of its own */
        for (i = 0; i < PAGES; i++)
            m[i] = mmap(NULL, (size_t) ps, (i & 1) ? PROT_READ : PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        lib$create_vm_zone(&zl, &alg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &lname, NULL, NULL);
        lib$get_vm(&n, &p, &zl);
        if (f) {
            while (fgets(line, sizeof line, f)) total += strlen(line);
            fclose(f);
        }
        CHECK(total > 3 * 4096, "the table of mappings is longer than three reads of VMSRT's");
        CHECK(vrt$zone_check_nx(&zl) == SS$_NORMAL && vrt$zone_check_nx(&z) == SS$_NORMAL,
              "VRT$ZONE_CHECK_NX finds its mappings wherever they stand in it");
        for (i = 0; i < PAGES; i++)
            if (m[i] != MAP_FAILED) munmap(m[i], (size_t) ps);
        lib$free_vm(&n, &p, &zl);
        lib$delete_vm_zone(&zl);
    }
    lib$delete_vm_zone(&zx);
    lib$delete_vm_zone(&zf);
    lib$delete_vm_zone(&zq);
    lib$delete_vm_zone(&z);
    (void) zn;
}

int main(int argc, char **argv)
{
    /* started again by naming_child_ok, with an environment of its own */
    if (argc == 3 && !strcmp(argv[1], "--naming-child")) return naming_child(argv[2]);
    setvbuf(stdout, NULL, _IONBF, 0);
    test_zones();
    test_zone_links();
    test_arrays();
    test_str();
    test_str_signals();
    test_lines();
    printf("\n%d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
