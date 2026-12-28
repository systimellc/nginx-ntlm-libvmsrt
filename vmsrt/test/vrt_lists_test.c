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
 * vrt_lists_test.c - the entries of a zone's lists, and the dimensions of
 * an array descriptor
 *
 * Two things VMSRT must not believe as they stand, and one limit:
 *
 *   - What a free block and a block parked on a lookaside list say of
 *     themselves - their links, their size. These words are the first a
 *     write past the end of the block in front reaches. The tests write
 *     them over the way such a write would and ask that the allocator
 *     refuses the entry (LIB$_BADTAGVAL, LIB$_BADZONE from the verifier),
 *     stores nothing where the links point, and leaves its lists as they
 *     were: with the words put back, the zone must verify as before.
 *   - What the links of real free blocks say of the list: written so that
 *     the list is a ring, or ends before its last node, they are refused
 *     too - and LIB$GET_VM returns.
 *   - An array descriptor has 1 to 255 dimensions, as on OpenVMS.
 *
 * make test builds and runs it twice (the Makefile, vrt_lists_test and
 * vrt_lists_test_O0). A program of its own, with the core's sources and
 * nothing else; by hand:
 *
 *   cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -pthread \
 *      -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *      -Iinclude -Isrc -o test/vrt_lists_test test/vrt_lists_test.c \
 *      src/movc.c src/ots.c src/vm_zone.c src/fatal.c src/descrip.c src/str.c
 *
 * Run it with the sanitizers and, without them, at -O0 as well: one of the
 * faults it is there for - a link read from an entry that has just been
 * refused - shows only where the compiler does not drop the read. It ends
 * with the number of checks and of failures, and with 1 if one failed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

#include "descrip.h"
#include "ssdef.h"
#include "libdef.h"
#include "libvmdef.h"
#include "lib$routines.h"
#include "vrt$routines.h"

/* the byte moves, which read and write the words of a block's header at
 * any address */
#include "vrt_int.h"

static int g_checks, g_fails;
#define CHECK(c, msg) do { g_checks++; if (c) printf("  ok   %s\n", msg); \
    else { g_fails++; printf("  FAIL %s  (%s:%d)\n", msg, __FILE__, __LINE__); } } while (0)

/* reference helpers: deliberately the simplest possible loops */
static int all_bytes(const void *a, unsigned char c, size_t n)
{
    const unsigned char *p = (const unsigned char *) a;
    size_t i;
    for (i = 0; i < n; i++)
        if (p[i] != c) return 0;
    return 1;
}

static int same(const void *a, const void *b, size_t n)
{
    const unsigned char *p = (const unsigned char *) a, *q = (const unsigned char *) b;
    size_t i;
    for (i = 0; i < n; i++)
        if (p[i] != q[i]) return 0;
    return 1;
}

static size_t clen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

#define SHOWBUF 4096
static unsigned int collect_line(struct dsc$descriptor *d, void *arg)
{
    char *buf = (char *) arg;
    size_t have = clen(buf), i;
    if (have + d->dsc$w_length + 2 < SHOWBUF) {
        for (i = 0; i < d->dsc$w_length; i++) buf[have + i] = d->dsc$a_pointer[i];
        buf[have + d->dsc$w_length] = '\n';
        buf[have + d->dsc$w_length + 1] = '\0';
    }
    return SS$_NORMAL;
}

static int contains(const char *s, const char *w)
{
    size_t n = clen(w), m = clen(s), i;
    for (i = 0; i + n <= m; i++)
        if (same(s + i, w, n)) return 1;
    return 0;
}

/* ================================================================== */
/* The lists of a zone, damaged: every entry is examined before it is used
 * (vm_zone.c, fnode_ok, la_ok, neighbours_ok). The tests write into the
 * headers of blocks the way an overflow of the block in front would, so
 * they know the layout of a block in a zone of the default alignment: the
 * header is 32 bytes in front of the address a caller holds; its first
 * word is the size, with the flags in the low four bits (1: in use, 2: the
 * block in front is in use); zone and magic follow; then two words - of a
 * free block the links (next, previous), of a parked one the link and the
 * keyed sum. A free block ends with its keyed sum and its size. */
#define T_HDR     32u               /* the header in front of a caller's bytes  */
#define T_TAIL    16u               /* header and trailer make a block 48 longer */
#define T_BLOCK   112u              /* the block of a request of 64 bytes        */
#define T_INUSE   ((uintptr_t) 1)
#define T_PINUSE  ((uintptr_t) 2)
#define T_PARKED  ((uintptr_t) 4)

static char *blk_of(void *p)
{
    return (char *) p - T_HDR;
}

static uintptr_t word_at(const char *at)
{
    uintptr_t v;
    vrt$$move(&v, at, sizeof v);
    return v;
}

static void word_to(char *at, uintptr_t v)
{
    vrt$$move(at, &v, sizeof v);
}

static size_t blk_size(const char *b)
{
    return (size_t) (word_at(b) & ~(uintptr_t) 15);
}

/* Memory outside every zone that a link written over could point to: two
 * addresses in it, aligned as blocks are, so that they pass the first
 * question asked of a link and it is the second that refuses them. */
static char g_outside[192];

static char *outside(int k)
{
    char *p = (char *) (((uintptr_t) g_outside + 15u) & ~(uintptr_t) 15);
    return p + 80 * k;
}

static int outside_whole(void)
{
    return all_bytes(g_outside, 0xA5, sizeof g_outside);
}

/* a first-fit zone with four blocks of 64 bytes, one behind the other */
static unsigned int zone_of_four(char **p)
{
    unsigned int z = 0;
    int ff = LIB$K_VM_FIRST_FIT, n = 64, i;
    lib$create_vm_zone(&z, &ff, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    for (i = 0; i < 4; i++) {
        p[i] = NULL;
        lib$get_vm(&n, &p[i], &z);
    }
    return z;
}

/* a first-fit zone with seven blocks of 64 bytes, of which the second, the
 * fourth and the sixth are given back in this order: three free blocks that
 * do not touch, and the free list is r[5], r[3], r[1], the rest of the area */
static unsigned int zone_with_three_free(char **r)
{
    unsigned int z = 0;
    int ff = LIB$K_VM_FIRST_FIT, n = 64, i;
    lib$create_vm_zone(&z, &ff, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    for (i = 0; i < 7; i++) {
        r[i] = NULL;
        lib$get_vm(&n, &r[i], &z);
    }
    for (i = 1; i < 7; i += 2) lib$free_vm(&n, &r[i], &z);
    return z;
}

/* LIB$GET_VM of n bytes from zone z in a child process, which is given five
 * seconds: T_REFUSED if it answered LIB$_BADTAGVAL, T_GIVEN if it handed a
 * block out, T_OTHER for another status, 0 if it did not return. An
 * allocator that believes a list made a ring walks it without end; in a
 * child that fails one check and not the run of the tests. The child has
 * its own copy of the zone: the parent's is as it was, whatever it did. */
#define T_REFUSED 1
#define T_GIVEN   2
#define T_OTHER   3
static int get_in_child(unsigned int z, int n)
{
    int status = 0, answer = 0;
    pid_t pid;

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        char *q = NULL;
        unsigned int st;
        alarm(5);
        st = lib$get_vm(&n, &q, &z);
        _exit(st == LIB$_BADTAGVAL ? T_REFUSED : st == SS$_NORMAL ? T_GIVEN : T_OTHER);
    }
    if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status)) answer = WEXITSTATUS(status);
    return answer;
}

static void test_zone_lists(void)
{
    static char show[SHOWBUF];
    unsigned int z, zq = 0, fz = 0;
    int ff = LIB$K_VM_FIRST_FIT, qf = LIB$K_VM_QUICK_FIT, qarg = 8, n = 64, big = 128, wide = 96, room = 200, rest_n, i;
    int same_place = 0;
    unsigned int fill1 = LIB$M_VM_FREE_FILL1;
    char *p[4], *r[7], *q = NULL, *b1, *b2, *b3, *b5, *rem, *end, *fake, *named, *x = NULL, *y = NULL, *w = NULL;
    char *at_a = NULL, *at_b = NULL;
    uintptr_t next0, prev0, head0, w16, w24, foot0, sum_free, sum_a = 0, sum_b = 0;
    uint64_t mapped, inuse, blocks;
    size_t rest;

    printf("== the lists of a zone, damaged\n");
    vrt$$fill(g_outside, 0xA5, sizeof g_outside);

    /* ---- the links of a free block, written over ---------------------- */
    z = zone_of_four(p);
    lib$free_vm(&n, &p[1], &z);                 /* p[1]: the head of the free list */
    b1 = blk_of(p[1]);
    rem = blk_of(p[3]) + T_BLOCK;               /* the rest of the area, free      */
    next0 = word_at(b1 + 16);
    prev0 = word_at(b1 + 24);
    CHECK(blk_size(b1) == T_BLOCK && next0 == (uintptr_t) rem && prev0 == 0 &&
          lib$verify_vm_zone(&z) == SS$_NORMAL,
          "a block given back is the head of the free list, before the rest of the area");
    /* what the classic attack writes: taken out of the list as it stands,
     * the block stores each of the two addresses through the other */
    word_to(b1 + 16, (uintptr_t) outside(0));
    word_to(b1 + 24, (uintptr_t) outside(1));
    CHECK(lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL && outside_whole(),
          "LIB$GET_VM: links of a free block written over -> LIB$_BADTAGVAL, nothing stored where they point");
    CHECK(lib$free_vm(&n, &p[0], &z) == LIB$_BADTAGVAL && outside_whole(),
          "LIB$FREE_VM of the block in front: not merged with it -> LIB$_BADTAGVAL");
    CHECK(vrt$vm_check(&p[0], &z) == LIB$_BADTAGVAL, "VRT$VM_CHECK of the block in front finds it");
    CHECK(lib$verify_vm_zone(&z) == LIB$_BADZONE && outside_whole(),
          "LIB$VERIFY_VM_ZONE -> LIB$_BADZONE: no link read from an entry that did not pass");
    show[0] = 0;
    CHECK(lib$show_vm_zone(&z, (int[]) { 3 }, collect_line, show) == SS$_NORMAL && !contains(show, "Free block"),
          "LIB$SHOW_VM_ZONE lists no entry from the damaged one on");
    /* links that stay inside the zone are not believed for that */
    word_to(b1 + 16, next0);
    word_to(b1 + 24, (uintptr_t) rem);          /* a free block, which does not name b1 as its next */
    CHECK(lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL,
          "a link to a free block of the zone that does not link back -> LIB$_BADTAGVAL");
    word_to(b1 + 24, prev0);
    word_to(b1 + 16, (uintptr_t) blk_of(p[2])); /* a block of the zone, in use */
    CHECK(lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL,
          "a link to a block of the zone that is in use -> LIB$_BADTAGVAL");
    word_to(b1 + 16, (uintptr_t) blk_of(p[2]) + 4u);
    CHECK(lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL,
          "a link to an address in the zone that no block can have: refused unread -> LIB$_BADTAGVAL");
    /* 16: aligned, and not mapped - a walk that reads through it faults */
    word_to(b1 + 16, 16);
    show[0] = 0;
    CHECK(lib$verify_vm_zone(&z) == LIB$_BADZONE &&
          lib$show_vm_zone(&z, (int[]) { 3 }, collect_line, show) == SS$_NORMAL &&
          lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL,
          "a link to memory that is not mapped: verifier, listing and LIB$GET_VM do not read through it");
    word_to(b1 + 16, next0);
    q = NULL;
    CHECK(lib$verify_vm_zone(&z) == SS$_NORMAL && lib$get_vm(&n, &q, &z) == SS$_NORMAL && q == p[1],
          "refusing changed nothing: with the links put back the zone verifies and the block is handed out");
    lib$delete_vm_zone(&z);

    /* ---- its size, written over ---------------------------------------- */
    /* No address has to be known for this one: a larger size, the same
     * number where the footer of a block of that size would lie, and behind
     * it what a parked block's header begins with (a block nobody examines
     * as a neighbour: nothing merges with it) - all of it in the bytes of
     * the block behind, which belong to a caller. */
    z = zone_of_four(p);
    lib$free_vm(&n, &p[1], &z);
    b1 = blk_of(p[1]);
    head0 = word_at(b1);
    word_to(b1, (uintptr_t) (T_BLOCK + 64u) | T_PINUSE);
    word_to(b1 + T_BLOCK + 64u - sizeof(uintptr_t), (uintptr_t) (T_BLOCK + 64u));
    word_to(b1 + T_BLOCK + 64u, (uintptr_t) T_BLOCK | T_INUSE | T_PARKED);
    CHECK(lib$get_vm(&big, &q, &z) == LIB$_BADTAGVAL && lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL,
          "a free block's size written over, with the footer to match: not believed (keyed sum) -> LIB$_BADTAGVAL");
    CHECK(lib$verify_vm_zone(&z) == LIB$_BADZONE, "LIB$VERIFY_VM_ZONE finds the size");
    word_to(b1, head0);
    CHECK(lib$verify_vm_zone(&z) == SS$_NORMAL, "with the size put back the zone verifies");

    /* ---- a free block somebody built ------------------------------------ */
    /* in the bytes of p[0], complete: header, zone and magic, a sum taken
     * from a real free block, a footer - and linked in as the node behind
     * the list's head, which is made to name it as its next. (Named as the
     * head's previous node it would be refused for that alone: a head has
     * none - the ring further down.) */
    fake = p[0];
    w16 = word_at(b1 + 16);
    word_to(fake, (uintptr_t) 48u | T_PINUSE);
    vrt$$move(fake + 8, b1 + 8, 8);                        /* zone and magic        */
    word_to(fake + 16, 0);
    word_to(fake + 24, (uintptr_t) b1);                    /* its previous: the head */
    vrt$$move(fake + 32, b1 + T_BLOCK - 16u, 8);           /* a real block's sum    */
    word_to(fake + 40, 48u);
    word_to(b1 + 16, (uintptr_t) fake);
    CHECK(lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL && word_at(fake + 24) == (uintptr_t) b1,
          "a free block built in a caller's bytes, named as a neighbour: no node (keyed sum) -> LIB$_BADTAGVAL");
    word_to(b1 + 16, w16);

    /* ---- the footer of the free block in front -------------------------- */
    b2 = blk_of(p[2]);
    foot0 = word_at(b2 - sizeof(uintptr_t));
    word_to(b2 - sizeof(uintptr_t), (uintptr_t) 0 - 64u);
    CHECK(foot0 == T_BLOCK && vrt$vm_check(&p[2], &z) == LIB$_BADTAGVAL &&
          lib$free_vm(&n, &p[2], &z) == LIB$_BADTAGVAL,
          "a footer whose size wraps around to an address behind the block -> LIB$_BADTAGVAL, no fault");
    word_to(b2 - sizeof(uintptr_t), 48u);
    CHECK(lib$free_vm(&n, &p[2], &z) == LIB$_BADTAGVAL,
          "a footer that leads into the middle of the free block -> LIB$_BADTAGVAL");
    word_to(b2 - sizeof(uintptr_t), foot0);
    CHECK(lib$free_vm(&n, &p[2], &z) == SS$_NORMAL && lib$verify_vm_zone(&z) == SS$_NORMAL,
          "with the footer put back the block is freed and merged, and the zone verifies");

    /* ---- the sum of a block that was merged away ------------------------- */
    /* p[1] and p[2] are one free block now. Its header written back to the
     * size p[1] had alone would find p[1]'s old footer still in place, and
     * behind it the header p[2] had (made to say "parked" here, so that it
     * passes as a neighbour) - and must not find p[1]'s old sum. */
    head0 = word_at(b1);
    word_to(b1, (uintptr_t) T_BLOCK | T_PINUSE);
    word_to(b2, (uintptr_t) T_BLOCK | T_INUSE | T_PARKED);
    CHECK((head0 & ~(uintptr_t) 15) == 2u * T_BLOCK && word_at(b1 + T_BLOCK - sizeof(uintptr_t)) == T_BLOCK &&
          word_at(b1 + T_BLOCK - 16u) == 0 && lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL,
          "a merged block's header written back to its old size: the old sum is gone -> LIB$_BADTAGVAL");
    word_to(b1, head0);
    CHECK(lib$verify_vm_zone(&z) == SS$_NORMAL, "with the header put back the zone verifies");
    lib$delete_vm_zone(&z);

    /* ---- a block in use whose header says the block in front is free ---- */
    /* The flag is not in the header's checksum (the block in front changes
     * it), so an overflow of p[0] can clear it in p[1], put a size where the
     * footer would be and build the "free block" of that size in its own
     * bytes, with a node in front of it that names it. */
    z = zone_of_four(p);
    b1 = blk_of(p[1]);
    fake = b1 - 48u;                            /* inside p[0], 32 bytes in  */
    named = p[0];                               /* the node made to name it  */
    word_to(named + 16, (uintptr_t) fake);
    word_to(fake, (uintptr_t) 48u | T_PINUSE);
    vrt$$move(fake + 8, b1 + 8, 8);
    word_to(fake + 16, 0);
    word_to(fake + 24, (uintptr_t) named);
    word_to(fake + 32, (uintptr_t) 0x1122334455667788ULL);
    word_to(fake + 40, 48u);                    /* the footer in front of b1 */
    word_to(b1, word_at(b1) & ~T_PINUSE);
    CHECK(lib$free_vm(&n, &p[1], &z) == LIB$_BADTAGVAL && word_at(named + 16) == (uintptr_t) fake,
          "a block in use made to say the block in front is free, and one built there: not merged with it");
    lib$delete_vm_zone(&z);

    /* ---- an exact fit in front of damage -------------------------------- */
    /* The block behind the free one has a header that says "free", with
     * links to anywhere. The free block is examined with its neighbours
     * before it is taken; taken first and put back, it was merged with the
     * block that had just failed. */
    z = zone_of_four(p);
    lib$free_vm(&n, &p[1], &z);
    b2 = blk_of(p[2]);
    head0 = word_at(b2);
    w16 = word_at(b2 + 16);
    w24 = word_at(b2 + 24);
    word_to(b2, (uintptr_t) T_BLOCK);
    word_to(b2 + 16, (uintptr_t) outside(0));
    word_to(b2 + 24, (uintptr_t) outside(1));
    vrt$zone_stats(&z, &mapped, &inuse, &blocks);
    CHECK(lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL && outside_whole(),
          "an exact fit in front of a header written over to say \"free\": not handed out, nothing merged");
    word_to(b2, head0);
    word_to(b2 + 16, w16);
    word_to(b2 + 24, w24);
    {
        uint64_t m2, i2, k2;
        q = NULL;
        vrt$zone_stats(&z, &m2, &i2, &k2);
        CHECK(k2 == blocks && i2 == inuse && lib$verify_vm_zone(&z) == SS$_NORMAL &&
              lib$get_vm(&n, &q, &z) == SS$_NORMAL && q == p[1],
              "the free list is as it was: with the header put back the zone verifies and the block is handed out");
    }
    lib$delete_vm_zone(&z);

    /* ---- the end of an area ---------------------------------------------- */
    /* A block that takes all that is left of the area ends at the header
     * that ends the area - which an overflow of that block reaches. */
    z = 0;
    lib$create_vm_zone(&z, &ff, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    lib$get_vm(&n, &p[0], &z);
    rem = blk_of(p[0]) + T_BLOCK;
    rest = blk_size(rem);
    end = rem + rest;
    rest_n = (int) (rest - T_HDR - T_TAIL);
    q = NULL;
    CHECK(lib$get_vm(&rest_n, &q, &z) == SS$_NORMAL && q == rem + T_HDR && blk_size(rem) == rest &&
          (word_at(end) & 15u) == (T_INUSE | T_PINUSE) && blk_size(end) == 0,
          "a block that takes the rest of its area ends at the header that ends the area");
    word_to(end, 0);                            /* "free" */
    word_to(end + 16, (uintptr_t) outside(0));
    word_to(end + 24, (uintptr_t) outside(1));
    CHECK(vrt$vm_check(&q, &z) == LIB$_BADTAGVAL && lib$free_vm(&rest_n, &q, &z) == LIB$_BADTAGVAL &&
          outside_whole(),
          "the end of an area written over to say \"free\": the last block is not merged with it");
    lib$delete_vm_zone(&z);

    /* ---- a sum does not outlive its free block --------------------------- */
    z = 0;
    lib$create_vm_zone(&z, &ff, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    lib$get_vm(&wide, &p[0], &z);               /* 96 bytes: a block of 144          */
    lib$get_vm(&n, &p[1], &z);                  /* keeps it apart from the area's rest */
    lib$free_vm(&wide, &p[0], &z);
    b1 = blk_of(p[0]);
    sum_free = word_at(b1 + 144u - 16u);
    q = NULL;
    /* 64 bytes need 112 of the 144; the 32 left are no block: all of it */
    CHECK(lib$get_vm(&n, &q, &z) == SS$_NORMAL && q == p[0] && blk_size(b1) == 144u &&
          sum_free != 0 && word_at(b1 + 144u - 16u) == 0,
          "a free block handed out whole leaves no sum behind that could vouch for it again");
    lib$delete_vm_zone(&z);

    /* ---- blocks given back in every order -------------------------------- */
    z = zone_of_four(p);
    lib$free_vm(&n, &p[1], &z);
    lib$free_vm(&n, &p[3], &z);                 /* merges with the rest behind it       */
    lib$free_vm(&n, &p[2], &z);                 /* merges in front and behind           */
    i = lib$verify_vm_zone(&z) == SS$_NORMAL;
    lib$free_vm(&n, &p[0], &z);                 /* merges with all of it                */
    vrt$zone_stats(&z, &mapped, &inuse, &blocks);
    show[0] = 0;
    lib$show_vm_zone(&z, (int[]) { 3 }, collect_line, show);
    q = NULL;
    CHECK(i && lib$verify_vm_zone(&z) == SS$_NORMAL && blocks == 0 && contains(show, "Free block") &&
          lib$get_vm(&n, &q, &z) == SS$_NORMAL && q == p[0],
          "blocks given back in any order merge into one free block that passes, and is listed");
    lib$delete_vm_zone(&z);

    /* ---- a built block with a real block's size and that block's sum ------ */
    /* The sum is of one address. (The sum the built block further up took
     * from a real one was of another size as well.) Here the built block
     * has the size of the real free block and that block's own sum, in 200
     * bytes a caller holds; the head is made to name it as its next. */
    z = 0;
    lib$create_vm_zone(&z, &ff, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    lib$get_vm(&room, &w, &z);
    for (i = 0; i < 3; i++) {
        p[i] = NULL;
        lib$get_vm(&n, &p[i], &z);
    }
    lib$free_vm(&n, &p[1], &z);
    b1 = blk_of(p[1]);
    fake = w;
    word_to(fake, (uintptr_t) T_BLOCK | T_PINUSE);
    vrt$$move(fake + 8, b1 + 8, 8);
    word_to(fake + 16, 0);
    word_to(fake + 24, (uintptr_t) b1);
    vrt$$move(fake + T_BLOCK - 16u, b1 + T_BLOCK - 16u, 8);
    word_to(fake + T_BLOCK - sizeof(uintptr_t), T_BLOCK);
    word_to(b1 + 16, (uintptr_t) fake);
    CHECK(lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL && word_at(fake + 24) == (uintptr_t) b1,
          "a built block of a real block's size with that block's sum: the sum is of one address only");
    lib$delete_vm_zone(&z);

    /* ---- a built block named as the previous node of a real one ----------- */
    /* A walk from the head does not get this far: the node in front of the
     * real one is refused first, because its next node does not name it.
     * But a free block is also examined by itself, when the block beside it
     * in memory is given back and is going to be merged with it. r[3] is
     * the list's second node and made to name a built block as its previous
     * one, which names it as its next; r[2], between r[1] and r[3], is
     * given back. */
    z = zone_with_three_free(r);
    b3 = blk_of(r[3]);
    b5 = blk_of(r[5]);
    fake = r[0];
    word_to(fake, (uintptr_t) 48u | T_PINUSE);
    vrt$$move(fake + 8, b3 + 8, 8);
    word_to(fake + 16, (uintptr_t) b3);
    word_to(fake + 24, (uintptr_t) b5);
    word_to(fake + 32, (uintptr_t) 0x1122334455667788ULL);
    word_to(fake + 40, 48u);
    word_to(b3 + 24, (uintptr_t) fake);
    CHECK(lib$free_vm(&n, &r[2], &z) == LIB$_BADTAGVAL && word_at(fake + 16) == (uintptr_t) b3,
          "a built block named as the previous node of a real one: the block beside that one is not merged with it");
    word_to(b3 + 24, (uintptr_t) b5);
    CHECK(lib$verify_vm_zone(&z) == SS$_NORMAL && lib$free_vm(&n, &r[2], &z) == SS$_NORMAL &&
          lib$verify_vm_zone(&z) == SS$_NORMAL,
          "with the link put back the block is given back and merged with both, and the zone verifies");
    lib$delete_vm_zone(&z);

    /* ---- a footer that leads to a real free block further in front -------- */
    /* p[1] is free, p[2] in use, and p[3] is given back. Its header is made
     * to say that the block in front is free, and the footer in front of it
     * gives the distance to p[1]: a real free block, which passes every
     * question asked of it alone - and does not end where the footer lies.
     * Merged with it, p[2] would lie inside a free block. */
    z = zone_of_four(p);
    lib$free_vm(&n, &p[1], &z);
    b1 = blk_of(p[1]);
    b3 = blk_of(p[3]);
    head0 = word_at(b3);
    foot0 = word_at(b3 - sizeof(uintptr_t));
    word_to(b3, head0 & ~T_PINUSE);
    word_to(b3 - sizeof(uintptr_t), (uintptr_t) (b3 - b1));
    CHECK(b3 - b1 == 2 * (int) T_BLOCK && lib$free_vm(&n, &p[3], &z) == LIB$_BADTAGVAL,
          "a footer that leads to a real free block further in front: not merged across the block between");
    word_to(b3, head0);
    word_to(b3 - sizeof(uintptr_t), foot0);
    CHECK(lib$verify_vm_zone(&z) == SS$_NORMAL && vrt$vm_check(&p[2], &z) == SS$_NORMAL,
          "with header and footer put back the zone verifies, and the block between is whole");
    lib$delete_vm_zone(&z);

    /* ---- the links of real free blocks: a ring ---------------------------- */
    /* These links are in no sum, and every node here is a real free block.
     * The head is given the list's third node as its previous one, and that
     * node the head as its next: each of the three names its neighbours and
     * is named by them. A walk for a size none of them has would go round
     * without end - so LIB$GET_VM is called in a child. */
    z = zone_with_three_free(r);
    b1 = blk_of(r[1]);
    b3 = blk_of(r[3]);
    b5 = blk_of(r[5]);
    next0 = word_at(b1 + 16);
    CHECK(word_at(b5 + 16) == (uintptr_t) b3 && word_at(b3 + 16) == (uintptr_t) b1 && word_at(b5 + 24) == 0 &&
          lib$verify_vm_zone(&z) == SS$_NORMAL,
          "three free blocks that do not touch: the list is the last one freed, the second, the first, the rest");
    word_to(b5 + 24, (uintptr_t) b1);
    word_to(b1 + 16, (uintptr_t) b5);
    CHECK(get_in_child(z, room) == T_REFUSED,
          "a list made a ring: LIB$GET_VM of a size no node has returns, with LIB$_BADTAGVAL");
    CHECK(get_in_child(z, n) == T_REFUSED,
          "... and the head, which names a previous node, is not handed out though it fits");
    CHECK(lib$verify_vm_zone(&z) == LIB$_BADZONE, "LIB$VERIFY_VM_ZONE finds the ring");
    word_to(b5 + 24, 0);
    word_to(b1 + 16, next0);
    /* a ring behind the head: the second and the third node name each other */
    prev0 = word_at(b3 + 24);
    word_to(b1 + 16, (uintptr_t) b3);
    word_to(b3 + 24, (uintptr_t) b1);
    CHECK(prev0 == (uintptr_t) b5 && get_in_child(z, room) == T_REFUSED && get_in_child(z, n) == T_REFUSED,
          "a ring behind the head: the head's next node does not name the head -> LIB$_BADTAGVAL");
    word_to(b1 + 16, next0);
    word_to(b3 + 24, prev0);
    q = NULL;
    CHECK(lib$verify_vm_zone(&z) == SS$_NORMAL && lib$get_vm(&n, &q, &z) == SS$_NORMAL && q == r[5],
          "with the links put back the zone verifies and the head is handed out");
    lib$delete_vm_zone(&z);

    /* ---- the links of real free blocks: a list cut short ------------------ */
    /* A next link set to 0 makes its node the list's last. Believed, the
     * free blocks behind it are lost to the zone - it maps a new area
     * though it has the room - and nothing has failed. The zone counts the
     * nodes of its list: a next link of 0 is taken from the last of them
     * only. */
    z = zone_with_three_free(r);
    b3 = blk_of(r[3]);
    b5 = blk_of(r[5]);
    vrt$zone_stats(&z, &mapped, &inuse, &blocks);
    word_to(b5 + 16, 0);
    CHECK(lib$get_vm(&n, &q, &z) == LIB$_BADTAGVAL,
          "the head's next link set to 0: the head is not taken - it is not the last of the zone's nodes");
    {
        uint64_t m2, i2, k2;
        unsigned int st = lib$get_vm(&room, &q, &z);
        vrt$zone_stats(&z, &m2, &i2, &k2);
        CHECK(st == LIB$_BADTAGVAL && m2 == mapped,
              "a size the node in front of the cut does not have: LIB$_BADTAGVAL, and no new area in place of the lost blocks");
    }
    CHECK(lib$verify_vm_zone(&z) == LIB$_BADZONE, "LIB$VERIFY_VM_ZONE finds the cut");
    word_to(b5 + 16, (uintptr_t) b3);
    /* a cut behind the head: the walk that passes the head comes to it */
    next0 = word_at(b3 + 16);
    word_to(b3 + 16, 0);
    CHECK(lib$get_vm(&room, &q, &z) == LIB$_BADTAGVAL,
          "the second node's next link set to 0: the walk that comes to it reports it");
    word_to(b3 + 16, next0);
    q = NULL;
    CHECK(lib$verify_vm_zone(&z) == SS$_NORMAL && lib$get_vm(&room, &q, &z) == SS$_NORMAL && q != NULL &&
          lib$verify_vm_zone(&z) == SS$_NORMAL,
          "with the links put back the walk goes to the list's last node and takes from it, and the zone verifies");
    /* the count starts again with the list */
    q = NULL;
    CHECK(lib$reset_vm_zone(&z) == SS$_NORMAL && lib$get_vm(&n, &q, &z) == SS$_NORMAL && q != NULL &&
          lib$verify_vm_zone(&z) == SS$_NORMAL,
          "LIB$RESET_VM_ZONE: the zone counts the nodes of its new list from none");
    lib$delete_vm_zone(&z);

    /* ---- the free fill is whole ------------------------------------------- */
    lib$create_vm_zone(&fz, &ff, NULL, &fill1, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    lib$get_vm(&n, &p[0], &fz);
    lib$get_vm(&n, &p[1], &fz);
    vrt$$fill(p[0], 0x11, 64);
    lib$free_vm(&n, &p[0], &fz);
    CHECK(all_bytes(p[0], 0xFF, 64) && lib$verify_vm_zone(&fz) == SS$_NORMAL,
          "LIB$M_VM_FREE_FILL1: every byte the caller had is filled - sum and footer lie behind them");
    lib$delete_vm_zone(&fz);

    /* ---- a parked block --------------------------------------------------- */
    lib$create_vm_zone(&zq, &qf, &qarg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    lib$get_vm(&n, &x, &zq);
    lib$get_vm(&n, &p[1], &zq);                 /* behind x in memory, stays in use     */
    lib$get_vm(&n, &p[0], &zq);
    lib$free_vm(&n, &p[0], &zq);
    lib$free_vm(&n, &x, &zq);                   /* x: the head of its lookaside list, p[0] behind it */
    b1 = blk_of(x);
    head0 = word_at(b1);
    w16 = word_at(b1 + 16);
    CHECK(w16 == (uintptr_t) blk_of(p[0]) && (head0 & (T_INUSE | T_PARKED)) == (T_INUSE | T_PARKED) &&
          lib$verify_vm_zone(&zq) == SS$_NORMAL,
          "a block given back to a lookaside list: parked, linked to the one parked before it");
    word_to(b1 + 16, 16);
    CHECK(lib$get_vm(&n, &y, &zq) == LIB$_BADTAGVAL && lib$verify_vm_zone(&zq) == LIB$_BADZONE,
          "a parked block whose link was written over is not taken -> LIB$_BADTAGVAL; the verifier, no fault");
    word_to(b1 + 16, w16);
    word_to(b1, head0 + 16u);
    CHECK(lib$get_vm(&n, &y, &zq) == LIB$_BADTAGVAL,
          "a parked block whose size was written over is not taken -> LIB$_BADTAGVAL");
    word_to(b1, head0);
    b1[8] = (char) (b1[8] ^ 1);
    CHECK(lib$get_vm(&n, &y, &zq) == LIB$_BADTAGVAL,
          "a parked block that names another zone is not taken -> LIB$_BADTAGVAL");
    b1[8] = (char) (b1[8] ^ 1);
    /* the block behind x in memory is p[1], in use: with its trailer hit,
     * x lies next to damage and stays where it is */
    p[1][64] = (char) (p[1][64] ^ 0x5A);
    CHECK(p[1] == x + T_BLOCK && lib$get_vm(&n, &y, &zq) == LIB$_BADTAGVAL && word_at(b1) == head0,
          "a parked block in front of a damaged one is not taken: examined where it lies");
    p[1][64] = (char) (p[1][64] ^ 0x5A);
    y = NULL;
    CHECK(lib$verify_vm_zone(&zq) == SS$_NORMAL && lib$get_vm(&n, &y, &zq) == SS$_NORMAL && y == x &&
          lib$get_vm(&n, &y, &zq) == SS$_NORMAL && y == p[0],
          "put back as it was, the block is taken, and the one behind it after it");
    lib$delete_vm_zone(&zq);

    /* ---- a parked block whose size ends at a later block ------------------- */
    /* The size written over above ended in the middle of the block behind,
     * which the examination of the neighbours refuses by itself. This one
     * ends where the block after that begins - a parked block, which nobody
     * examines as a neighbour: only the sum, which holds the size, is left
     * to refuse it. */
    zq = 0;
    x = NULL;
    lib$create_vm_zone(&zq, &qf, &qarg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    lib$get_vm(&n, &x, &zq);
    lib$get_vm(&n, &p[1], &zq);
    lib$get_vm(&n, &p[0], &zq);
    lib$free_vm(&n, &p[0], &zq);
    lib$free_vm(&n, &x, &zq);
    b1 = blk_of(x);
    head0 = word_at(b1);
    word_to(b1, head0 + T_BLOCK);
    CHECK(p[1] == x + T_BLOCK && p[0] == x + 2 * T_BLOCK && (head0 & (T_INUSE | T_PARKED)) == (T_INUSE | T_PARKED) &&
          lib$get_vm(&n, &y, &zq) == LIB$_BADTAGVAL,
          "a parked block's size written over to end at a later block: not taken (the sum holds the size)");
    word_to(b1, head0);
    CHECK(lib$verify_vm_zone(&zq) == SS$_NORMAL, "with the parked block's size put back the zone verifies");
    lib$delete_vm_zone(&zq);

    /* ---- the key ----------------------------------------------------------- */
    /* Two zones, one after the other, as a rule come to lie at one address;
     * the first free block behind a block of 64 bytes is then the same in
     * both, address and size, and its sum must not be: without the key it
     * would be one anybody can work out. (Where no two of eight zones share
     * their address, there is nothing to compare and nothing is checked.) */
    for (i = 0; i < 8 && !same_place; i++) {
        size_t s;
        z = 0;
        q = NULL;
        lib$create_vm_zone(&z, &ff, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        lib$get_vm(&n, &q, &z);
        at_b = blk_of(q) + T_BLOCK;
        s = blk_size(at_b);
        sum_b = word_at(at_b + s - 16u);
        lib$delete_vm_zone(&z);
        if (i > 0 && at_a == at_b) {
            same_place = 1;
        } else {
            at_a = at_b;
            sum_a = sum_b;
        }
    }
    if (same_place)
        CHECK(sum_a != sum_b && sum_a != 0 && sum_b != 0,
              "two zones at one address: the same free block, another sum - the sum is keyed");
    else
        printf("  --   no two zones at one address: the key of the sum is not checked in this run\n");
}

/* ================================================================== */
/* The number of dimensions of an array descriptor. OpenVMS names no limit
 * but the one the field has: DSC$B_DIMCT is a byte, so a descriptor has 1
 * to 255 dimensions. VMSRT took 31 at most before - one fewer than OpenVMS
 * BASIC allows an array - and what it did not take ended the process as a
 * program error. */
#define T_DIMS 255
typedef DSC$DESCRIPTOR_A_TYPE(T_DIMS) dsc_a255;

/* An array of n dimensions with 12 elements: every dimension is (1:1) but
 * the first, the middle and the last one, which are (0:1), (-1:1) and
 * (5:6). sub is the element (i, j, k) in those three. */
static void dims_bounds(unsigned int n, int *lb, int *ub)
{
    unsigned int k;
    for (k = 0; k < n; k++) lb[k] = ub[k] = 1;
    lb[0] = 0;
    lb[n / 2] = -1;
    lb[n - 1] = 5;
    ub[n - 1] = 6;
}

static void dims_sub(unsigned int n, int *sub, int i, int j, int k)
{
    unsigned int d;
    for (d = 0; d < n; d++) sub[d] = 1;
    sub[0] = i;
    sub[n / 2] = j;
    sub[n - 1] = k;
}

/* where (i, j, k) lies when the last subscript varies fastest, and when
 * the first one does */
static int dims_row(int i, int j, int k) { return (i * 3 + (j + 1)) * 2 + (k - 5); }
static int dims_col(int i, int j, int k) { return i + 2 * ((j + 1) + 3 * (k - 5)); }

typedef struct {
    int seen[16];
    int n;
} dims_walk;

static unsigned int dims_cb(char *element, const int *subscripts, void *arg)
{
    dims_walk *w = (dims_walk *) arg;
    int v;
    (void) subscripts;
    vrt$$move(&v, element, sizeof v);
    if (w->n < 16) w->seen[w->n] = v;
    w->n++;
    return SS$_NORMAL;
}

static void array_of(unsigned int n)
{
    static dsc_a255 a, f, s;
    static int lb[T_DIMS + 1], ub[T_DIMS + 1], sub[T_DIMS + 1], lo[T_DIMS + 1], hi[T_DIMS + 1], step[T_DIMS + 1];
    int data[12], fdat[12], i, j, k, l = 0, u = 0, ordered = 1, copied = 1;
    struct dsc$descriptor_a *dyn = NULL;
    char *at = NULL;
    uint64_t cnt = 0;
    dims_walk w;
    char text[160];
    unsigned int d;

    for (i = 0; i < 12; i++) { data[i] = 100 + i; fdat[i] = 0; }
    dims_bounds(n, lb, ub);
    snprintf(text, sizeof text, "an array of %u dimensions: made, counted, its last and its middle bounds read", n);
    CHECK(vrt$array_init(&a, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, (char *) data, n, lb, ub, 0) == SS$_NORMAL &&
          a.dsc$b_dimct == n && a.dsc$l_arsize == sizeof data &&
          vrt$array_count(&a, &cnt) == SS$_NORMAL && cnt == 12 &&
          vrt$array_bounds(&a, n, &l, &u) == SS$_NORMAL && l == 5 && u == 6 &&
          vrt$array_bounds(&a, n / 2 + 1, &l, &u) == SS$_NORMAL && l == -1 && u == 1 &&
          vrt$array_bounds(&a, n + 1, &l, &u) == SS$_BADPARAM, text);

    dims_sub(n, sub, 0, 1, 6);
    i = vrt$array_elem(&a, sub, &at) == SS$_NORMAL && at == (char *) &data[dims_row(0, 1, 6)];
    sub[n / 2] = 2;
    snprintf(text, sizeof text, "%u dimensions: an element by its subscripts; a subscript out of its bounds refused", n);
    CHECK(i && vrt$array_elem(&a, sub, &at) == SS$_BADPARAM, text);

    w.n = 0;
    j = vrt$array_iterate(&a, dims_cb, &w) == SS$_NORMAL && w.n == 12;
    for (i = 0; j && i < 12; i++) ordered = ordered && w.seen[i] == 100 + i;
    snprintf(text, sizeof text, "%u dimensions: every element visited once, the last subscript fastest", n);
    CHECK(j && ordered, text);

    /* the same elements stored by columns, filled from the first by their
     * subscripts */
    j = vrt$array_init(&f, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, (char *) fdat, n, lb, ub, 1) == SS$_NORMAL &&
        vrt$array_copy(&f, &a) == SS$_NORMAL;
    for (i = 0; i <= 1; i++)
        for (l = -1; l <= 1; l++)
            for (k = 5; k <= 6; k++) copied = copied && fdat[dims_col(i, l, k)] == data[dims_row(i, l, k)];
    dims_sub(n, sub, 0, 1, 6);
    snprintf(text, sizeof text, "%u dimensions: copied into an array stored by columns, element for element", n);
    CHECK(j && copied && vrt$array_elem(&f, sub, &at) == SS$_NORMAL && at == (char *) &fdat[dims_col(0, 1, 6)], text);

    /* a section: every second element of the middle dimension */
    for (d = 0; d < n; d++) { lo[d] = lb[d]; hi[d] = ub[d]; step[d] = 1; }
    step[n / 2] = 2;
    dims_sub(n, sub, 1, 0, 6);                  /* its second element there is the array's (.., 1, ..) */
    snprintf(text, sizeof text, "%u dimensions: a section with a step, its elements at the array's", n);
    CHECK(vrt$array_section(&s, &a, lo, hi, step) == SS$_NORMAL && s.dsc$b_class == DSC$K_CLASS_NCA &&
          s.dsc$b_dimct == n && vrt$array_count(&s, &cnt) == SS$_NORMAL && cnt == 8 &&
          vrt$array_elem(&s, sub, &at) == SS$_NORMAL && at == (char *) &data[dims_row(1, 1, 6)], text);

    snprintf(text, sizeof text, "%u dimensions: descriptor and data from a zone, and given back", n);
    CHECK(vrt$array_alloc(NULL, DSC$K_DTYPE_L, 4, n, lb, ub, 0, &dyn) == SS$_NORMAL && dyn &&
          dyn->dsc$b_dimct == n && dyn->dsc$l_arsize == sizeof data &&
          vrt$array_count(dyn, &cnt) == SS$_NORMAL && cnt == 12 &&
          vrt$array_free(NULL, dyn) == SS$_NORMAL, text);
}

static void test_array_dimensions(void)
{
    static dsc_a255 a;
    static int lb[T_DIMS + 2], ub[T_DIMS + 2];
    int data[12];

    printf("== array descriptors: 1 to 255 dimensions, as on OpenVMS\n");
    array_of(32);               /* what OpenVMS BASIC allows an array */
    array_of(T_DIMS);           /* all the descriptor's byte holds    */
    dims_bounds(T_DIMS + 1, lb, ub);
    vrt$$fill(&a, 0x5A, sizeof a);
    CHECK(vrt$array_init(&a, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, (char *) data, T_DIMS + 1, lb, ub, 0) == SS$_BADPARAM &&
          vrt$array_init(&a, DSC$K_CLASS_A, DSC$K_DTYPE_L, 4, (char *) data, 0, lb, ub, 0) == SS$_BADPARAM &&
          all_bytes(&a, 0x5A, sizeof a),
          "VRT$ARRAY_INIT: 256 dimensions and none are refused (SS$_BADPARAM), nothing written");
}

/* ================================================================== */
/* A descriptor of no dimensions is no array descriptor: a program error,
 * which ends the process with its report. In a child, whose standard error
 * stream is read here. */
static void test_no_dimensions(void)
{
    static char report[2048];
    struct dsc$descriptor_a arr;
    char room[8];
    int fds[2], status = 0;
    size_t n = 0;
    ssize_t got = 1;
    pid_t pid;

    report[0] = 0;
    if (pipe(fds) != 0) {
        CHECK(0, "a pipe for the report of the child");
        return;
    }
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        uint64_t count = 0;
        vrt$$fill(&arr, 0, sizeof arr);
        arr.dsc$w_length = 1;
        arr.dsc$b_dtype = DSC$K_DTYPE_T;
        arr.dsc$b_class = DSC$K_CLASS_A;
        arr.dsc$b_dimct = 0;
        arr.dsc$l_arsize = sizeof room;
        arr.dsc$a_pointer = room;
        dup2(fds[1], 2);
        close(fds[0]);
        close(fds[1]);
        vrt$array_count(&arr, &count);
        _exit(0);                       /* only if the process was not ended */
    }
    close(fds[1]);
    while (pid > 0 && got > 0 && n + 1 < sizeof report) {
        got = read(fds[0], report + n, sizeof report - 1 - n);
        if (got > 0) n += (size_t) got;
    }
    report[n] = 0;
    close(fds[0]);
    if (pid > 0) waitpid(pid, &status, 0);
    CHECK(pid > 0 && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT &&
          contains(report, "%SYSTEM-F-BADPARAM, bad parameter value - VRT$ARRAY_COUNT: "
                           "the number of dimensions is not 1 to 255"),
          "an array descriptor of no dimensions ends the process, with the report that says so");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    test_zone_lists();
    test_array_dimensions();
    test_no_dimensions();
    printf("\n%d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
