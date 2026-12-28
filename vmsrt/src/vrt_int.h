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
 * vrt_int.h - internal definitions of the VMSRT runtime
 */
#ifndef VRT_INT_H
#define VRT_INT_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
/* the public headers map LIB$XXX to lib$xxx with macros for callers; the
 * library itself must see only the lower-case names, or the VRT$UPPER
 * aliases below would alias a macro */
#define VRT$BUILD 1              /* no upper-case macros in our headers */

#include <stddef.h>
#include <stdint.h>
#include "descrip.h"
#include "ssdef.h"
#include "stsdef.h"
#include "libdef.h"
#include "libvmdef.h"
#include "strdef.h"
#include "lib$routines.h"
#include "str$routines.h"
#include "ots$routines.h"
#include "vrt$routines.h"
#include "vrt_plat.h"

/* an alias, not a wrapper: both names are the same code and address, so
 * comparing routine addresses works whichever spelling the caller used */
/* export the routine additionally under its upper-case VMS name: a GNU
 * alias with default visibility (ELF). */
#define VRT$UPPER(lower, UPPER) \
    extern __typeof__(lower) UPPER \
    __attribute__((alias(#lower), visibility("default")))

#define VRT$ALIGN_UP(x, a)   (((x) + ((a) - 1)) & ~((size_t) (a) - 1))
/* OpenVMS condition values: low bit set = success or information, clear =
 * warning, error or severe error; never compare with SS$_NORMAL */
#define VRT$OK(s)            (((s) & 1u) != 0)

/* ---- copy, fill, compare (movc.c) -------------------------------------- */
/* VMSRT uses these instead of memmove/memcpy, memset, memcmp, memchr,
 * strlen, strcmp and strstr. A copy or a fill of any length is one
 * LIB$MOVC5_64 call (source and destination described by 64-bit
 * descriptors); copies are correct for overlapping ranges (MOVC semantics). */
void   vrt$$move(void *dst, const void *src, size_t n);
void   vrt$$fill(void *dst, unsigned char c, size_t n);
/* 1: this build moves and fills long blocks with the processor's block
 * instructions (x86-64 inline assembler); 0: with C loops alone. For the
 * tests, which see the same bytes either way. */
int    vrt$$movc_asm(void);
int    vrt$$bcmp(const void *a, const void *b, size_t n);
const void *vrt$$bfind(const void *s, int c, size_t n);   /* memchr */
size_t vrt$$strlen(const char *s);
int    vrt$$streq(const char *a, const char *b);
int    vrt$$contains(const char *s, const char *w);

/* ---- a line of text (fatal.c) ------------------------------------------ */
/* What VMSRT says itself - the report of a program error, the message about
 * a damaged block, the lines of LIB$SHOW_VM_ZONE - is put together in a
 * line of fixed size and handed to the system as it stands. These routines
 * are VMSRT's whole formatting: text, a number in decimal or hexadecimal.
 * There is no printf here, no stream of the C library and no memory of its
 * heap; a line that is too long is cut, never continued somewhere else.
 *
 *   vrt$$line l;  l.n = 0;
 *   vrt$$line_text(&l, "zone ");  vrt$$line_num(&l, id, 10);
 *   vrt$$line_write(&l, 2);
 */
typedef struct {
    char   b[384];     /* the bytes of the line, without a line end or a NUL */
    size_t n;          /* how many of them are used                          */
} vrt$$line;
void vrt$$line_text(vrt$$line *l, const char *t);
/* decimal for base 10; otherwise "0x" and hexadecimal digits */
void vrt$$line_num(vrt$$line *l, uint64_t v, unsigned int base);
/* hexadecimal digits alone, at least `digits` of them (OpenVMS: %X0F) */
void vrt$$line_hex(vrt$$line *l, uint64_t v, unsigned int digits);
/* the line and a line end to the file descriptor fd, by write(2) */
void vrt$$line_write(const vrt$$line *l, int fd);

/* ---- zones (vm_zone.c) ------------------------------------------------ */
/* zone with this name, created on first use; 0 on failure */
unsigned int vrt$$named_zone(const char *name, int algorithm, int argument,
                             unsigned int extend_pagelets);
void        *vrt$$zalloc(unsigned int zone, size_t n);     /* zeroed  */
unsigned int vrt$$zstatus(void);    /* status of this thread's last vrt$$zalloc */
void         vrt$$zfree(unsigned int zone, void *p, size_t n);
unsigned int vrt$$zcheck(unsigned int zone, const void *p);   /* tags   */
/* tags, and the block's size is n bytes (LIB$_BADBLOSIZ otherwise): the
 * length of a class D string checked against the block it describes */
unsigned int vrt$$zcheck_len(unsigned int zone, const void *p, uint64_t n);

/* A program error - a descriptor a routine does not take, a required
 * argument that is missing (vrt$routines.h, "program errors"): reports it
 * (routine, condition, what is wrong, the descriptor d of form bits, 32 or
 * 64, or none with 0) and ends the process there. Does not return.
 * (fatal.c: a source of its own, so that a program that links one of the
 * routines that call it - movc.c alone, say - does not have to link the
 * zone allocator for it.) */
#define VRT$NORETURN __attribute__((noreturn))
VRT$NORETURN void vrt$$fatal(const char *routine, unsigned int condition, const char *why,
                             const void *d, int bits);

#endif
