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
 * dsc.h - strings as VMS descriptors, and byte copies through LIB$MOVC5 and
 * LIB$MOVC5_64
 *
 * The descriptor module of this project: the nginx module is written on
 * it, and CODING-STANDARDS.md is the list of the rules it serves. Not
 * every routine below has a caller here (the 64-bit strings that
 * own their memory, zalloc, the checked C strings, the control blocks);
 * the module is kept whole.
 *
 * Every string in a program built on it is a struct dsc$descriptor,
 * handled by the vmsrt STR$ routines at the place of use:
 *
 *   string constants   static const $DESCRIPTOR(name, "text") - class S;
 *                      constants used in several places of a file are
 *                      declared at its top, the others in the function
 *                      that uses them
 *   owned strings      class D, owned by STR$: $DESCRIPTOR_D(name) for
 *                      variables, dsc_init() for structure members;
 *                      STR$COPY_DX, STR$COPY_R, STR$APPEND, STR$CONCAT,
 *                      STR$TRANSLATE ...; released with STR$FREE1_DX
 *   views              class S descriptors pointing into other memory (a
 *                      word of a directive, a word of the command line,
 *                      another string): $DESCRIPTOR_S, or
 *                      dsc_view()/dsc_part() at run time. A view is never
 *                      a STR$ destination - STR$ would store into the
 *                      memory it points to (class S: copy and blank pad).
 *   comparisons        STR$COMPARE_EQL (0 = same length and bytes);
 *                      STR$CASE_BLIND_COMPARE only against ASCII constants
 *                      and only together with a length check, because it
 *                      pads the shorter string with blanks ("ab" equals
 *                      "ab ") and folds the DEC Multinational set. Against
 *                      an ASCII constant the folding cannot make a
 *                      difference: bytes >= 0x80 fold to bytes >= 0x80.
 *   positions          STR$POSITION and STR$FIND_FIRST_IN_SET count from 1
 *                      and return 0 for "not found", as on OpenVMS. The
 *                      accessors of dscacc.h (ch_at, rd_u8 ...) count from
 *                      0, as C does; every conversion between the two is
 *                      written out.
 *   status             STR$ routines return condition values, tested with
 *                      $VMS_STATUS_SUCCESS. They are checked wherever the
 *                      result decides what the program does. The text of
 *                      a fault report may come out shorter when memory
 *                      runs out; that is the only status ignored (dsc.c).
 *                      A failed STR$ call leaves its destination as it
 *                      was.
 *
 * The routines below exist only where STR$ has no counterpart: views,
 * number conversions, a search from the end. Everything else is STR$.
 *
 * No C library string or memory function is used anywhere: copies go
 * through LIB$MOVC5 (inside STR$) or LIB$MOVC5_64 (mem_move/mem_fill
 * below). Two constructs are avoided as well, because compilers implement
 * them with memcpy/memset calls even under -fno-builtin when they do not
 * optimise (clang's fast instruction selector): copying a structure
 * larger than 32 bytes by assignment, and zero-initialising an aggregate
 * ("= { 0 }"). The check of the calls (make check-calls) runs at -O0 and
 * -O2, with gcc and with clang.
 *
 * Memory
 *
 * Everything the program allocates comes from vmsrt:
 *
 *   strings            class D descriptors, allocated, grown and freed by
 *                      STR$ (STR$GET1_DX, STR$COPY_DX ..., STR$FREE1_DX)
 *   blocks             LIB$GET_VM / LIB$FREE_VM in a zone of the owner's:
 *                      the nginx module has one zone for each kind of
 *                      block it keeps (its configuration, the data of a
 *                      request's peer selection, the binding of a client
 *                      connection to its backend connection, the nodes of
 *                      the tree of those bindings). zalloc/zfree
 *                      below are the same two calls with the size kept in
 *                      front of the block.
 *   64-bit strings     dsc64_get1/dsc64_free1 below: one block from
 *                      LIB$GET_VM_64 in the owner's zone, described by a
 *                      64-bit descriptor
 *
 * vmsrt takes the memory of its zones from the system (mmap), never from
 * malloc, and checks them: every call that touches a block verifies its
 * header and trailer and those of its neighbours (an overrun by one byte
 * is found), VRT_VM_CHECK=full verifies the whole zone at every LIB$GET_VM
 * and LIB$FREE_VM, and the tests count what the zones still hold when
 * the last connection is gone. Why one allocator, and that one:
 *
 *   - a block goes back the way it came; there is no second allocator a
 *     pointer could be handed to by mistake;
 *   - a damaged block is found by the allocator that knows its shape, at
 *     the next call, instead of somewhere else later;
 *   - the program's memory is not the C library's heap, which nginx (its
 *     pools) and the system's libraries allocate from: a fault of theirs
 *     that damages that heap does not damage our strings and records, and
 *     a fault of ours shows up in a zone check instead of in their heap;
 *   - every kind of block has a zone of its own, so what a zone still
 *     holds can be counted: a path that forgets a block shows as a number
 *     that is not zero, in the zone of that kind (and a zone that is
 *     deleted takes with it whatever a path forgot in it).
 *
 * The C library is not called for memory or strings - nor for anything
 * else but a few system calls (the module's recv on a parked connection,
 * the fault report's write and signals). nginx/calls.txt and
 * common/calls.txt list those with the reason for each, vmsrt/calls.txt
 * those of VMSRT, and "make check"
 * fails for every other function of the C library: every name the C
 * library exports, in optimised and unoptimised objects. A list of
 * forbidden names only catches what somebody thought of.
 *
 * Memory that is not the program's, and how it goes back:
 *
 *   nginx              a request, a connection, a pool and the upstream's
 *                      peers are nginx's: the module reads and writes them
 *                      by their fields and frees nothing of nginx's
 *                      itself. What nginx allocates in a pool when the
 *                      module registers a cleanup there is nginx's.
 *   the system         the loader and the stacks of threads allocate for
 *                      themselves; the program hands them nothing of its
 *                      own to free.
 *
 * The stack: no function of the module or of this file keeps a buffer of
 * more than a kilobyte on it (gcc -fstack-usage, 27 Dec 2026: the largest
 * frames are a line of the fault report, 752 bytes, and in the module the
 * removal of a record from the tree, 512 bytes of descriptors). The nodes
 * of the tree themselves come from a zone.
 *
 * A descriptor holds at most 65535 bytes (dsc$w_length is a word). That
 * is the limit for every single string value - a word of nginx's
 * configuration, a header a client sends. What is not a string but
 * data - a socket address - is
 * described by a 64-bit descriptor (struct dsc64$descriptor, DSC64$ in
 * the OpenVMS Calling Standard), whose length is a quadword, and goes
 * from function to function as that descriptor, by reference, exactly as
 * a string does. The section "data past 65535 bytes" below has the
 * routines.
 */
#ifndef DSC_H
#define DSC_H

#include <stddef.h>
#include <stdint.h>

#include "descrip.h"
#include "ssdef.h"
#include "stsdef.h"
#include "strdef.h"
#include "libdef.h"
#include "str$routines.h"
#include "lib$routines.h"

#define DSC_MAX 65535u

/* ends the source list of STR$CONCAT (vmsrt: C has no argument count, so
 * the list is terminated by a null pointer of the parameter's type) */
#define DSC_END ((const struct dsc$descriptor *) 0)

/* one NUL byte: STR$CONCAT(&z, s, &dsc_nul, DSC_END) makes the
 * NUL-terminated copy a C API needs, in STR$ memory */
extern const struct dsc$descriptor dsc_nul;

/* ---- what STR$ has no routine for ---------------------------------------- */

/* an empty class D string, for structure members and array elements
 * (variables are declared with $DESCRIPTOR_D) */
void dsc_init(struct dsc$descriptor *d);

/* class S view of n bytes at p - the run-time form of $DESCRIPTOR_S.
 * SS$_NORMAL, or STR$_STRTOOLON when n does not fit the length word (the
 * view is then empty). */
unsigned int dsc_view(struct dsc$descriptor *v, const void *p, size_t n);

/* class S view of len bytes of s from byte offset off (0-based, like a C
 * index); both are clamped to s */
void dsc_part(struct dsc$descriptor *v, const struct dsc$descriptor *s, size_t off, size_t len);

/* the last c in s: 1-based position as STR$POSITION counts, 0 if none */
int dsc_rposition(const struct dsc$descriptor *s, char c);

/* appends v in decimal, or the bytes of a string as lower-case hex; STR$
 * status */
unsigned int dsc_append_u64(struct dsc$descriptor *d, uint64_t v);
unsigned int dsc_append_hex(struct dsc$descriptor *d, const struct dsc$descriptor *bytes);

/* decimal digits only, no sign, no overflow: 1 and *v; otherwise 0 */
int dsc_to_u64(const struct dsc$descriptor *s, uint64_t *v);

/* ---- a string's bytes, without handing out its pointer --------------------
 * A descriptor is passed by reference wherever a string goes from one
 * function to another: the length travels with the address, so the callee
 * cannot read or write past what the caller owns. Taking dsc$a_pointer out
 * of a descriptor and passing it on undoes that - the callee gets an address
 * and a length somebody typed next to it. The four routines below cover the
 * places where code used to do so for a whole string; dsc$a_pointer itself is
 * then left to two kinds of code:
 *   - the routines that implement strings and the accessors (dsc.c,
 *     dscacc.h): a character or a byte of a string is reached through
 *     ch_at, rd_u8 and their kin, which hold the index against the length;
 *   - a call into something that knows no descriptors - the operating
 *     system, nginx. Where such a callee takes the length (write, a "%*s"
 *     of nginx's log), the descriptor's own length is passed
 *     with the pointer; where it wants a C string (a name for getpwnam,
 *     say), the pointer is that of a string known
 *     to end in a NUL: a $DESCRIPTOR constant (a C literal ends in one,
 *     outside the counted length), or a copy made with dsc_nul
 *     (STR$CONCAT(&z, s, &dsc_nul, DSC_END)). */

/* Overwrite the bytes of s with zeros - for a secret before its memory
 * goes back to STR$, which does not clear what it frees. The string keeps its length; a null or empty string
 * is left alone. */
void dsc_wipe(struct dsc$descriptor *s);

/* 1 if a and b have the same length and the same bytes, taking the same
 * time whatever the bytes are (see mem_eq_ct) - for secrets and ids. The
 * lengths are not secret: differing ones return 0 at once. */
int dsc_eq_ct(const struct dsc$descriptor *a, const struct dsc$descriptor *b);

/* Store the bytes of src into dst from byte offset off (0-based), inside
 * dst's CURRENT length: nothing grows, nothing is allocated. Returns 1, or 0
 * - with dst untouched - if src would not fit there. For filling a string
 * that was sized beforehand (STR$GET1_DX) piece by piece, where appending
 * would copy the whole string for every piece. dst must be memory that may
 * be written - a class D string or a view of a buffer, never a constant. */
int dsc_put(struct dsc$descriptor *dst, size_t off, const struct dsc$descriptor *src);

/* The C string of a descriptor, for a callee that takes no length - the C
 * library's calls that take a name (getpwnam for a user, say). Two forms,
 * because a string can end in
 * a NUL in two ways, and each form CHECKS that it does instead of trusting
 * the caller's reading of the code:
 *
 *   dsc_z    for a string built to end in one: STR$CONCAT(&z, s, &dsc_nul,
 *            DSC_END). The NUL is the last counted byte.
 *   dsc_zk   for a $DESCRIPTOR constant: the C literal behind it ends in a
 *            NUL that the length does not count. ONLY for such constants -
 *            the check reads the byte after the string, which exists for a
 *            literal and for nothing else (on any other string the address
 *            sanitizer of the tests reports that read).
 *
 * A string that fails the check is not passed on: the callee gets an empty
 * C string and fails in its own way (no such user, no such file)
 * rather than reading on through memory until it meets a zero. */
const char *dsc_z(const struct dsc$descriptor *z);
const char *dsc_zk(const struct dsc$descriptor *k);

/* Copy the bytes of s into the block dst of cap bytes; returns how many were
 * copied, which is less than the length of s when the block is smaller. For
 * the few fixed-size fields that are not descriptors. */
size_t dsc_copy_out(void *dst, size_t cap, const struct dsc$descriptor *s);

/* ---- bytes --------------------------------------------------------------- */
/* Copies and fills of any length: one LIB$MOVC5_64 call (vmsrt, MOVC5 for
 * data longer than a word, source and destination as 64-bit descriptors),
 * correct for overlapping ranges like MOVC5 itself. A fill is MOVC5 with a
 * source of length 0.                                                    */
void   mem_move(void *dst, const void *src, size_t n);
void   mem_fill(void *dst, unsigned char c, size_t n);
int    mem_eq(const void *a, const void *b, size_t n);
int    mem_eq_ct(const void *a, const void *b, size_t n);   /* constant time */
/* length of a NUL-terminated string an API handed over (argv, getenv) */
size_t z_len(const char *z);

/* ---- data past 65535 bytes: 64-bit descriptors (DSC64$) --------------------
 * A 32-bit descriptor's length is a word. Data that can be longer is NOT
 * passed as an address and a length next to it - that is the form the
 * descriptor exists to replace: the callee would have to believe a number
 * somebody typed beside a pointer. It is described by a 64-bit descriptor
 * and goes by reference, like every string:
 *
 *   struct dsc64$descriptor   dsc64$w_mbo = 1 and dsc64$l_mbmo = -1 mark the
 *                             form (descrip.h), dsc64$q_length and
 *                             dsc64$pq_pointer are the string
 *   constants                 $DESCRIPTOR64(name, "text"), or
 *                             $DESCRIPTOR64_A(name, array) for a byte array
 *                             (a constant table)
 *   views                     dsc64_view, dsc64_of, dsc64_part, dsc64_from_z:
 *                             class S, memory somebody else owns
 *   owned                     dsc64_get1 / dsc64_free1: memory from
 *                             LIB$GET_VM_64 in a vmsrt zone - see "whose
 *                             memory" below
 *
 * STR$ and a 64-bit descriptor. On OpenVMS every STR$ routine takes a
 * descriptor of either form and tells them apart by the two marks. vmsrt's
 * do not, and must not: on this port offset 4 of a 32-bit descriptor - where
 * the MBMO mark of the 64-bit form stands - is compiler padding, whose
 * content nothing defines (descrip.h, $IS_DESC64; str.c, src_of). A
 * one-character string with -1 left in its padding would be read as a
 * 64-bit descriptor. So here THE TYPE SAYS THE FORM, at compile time:
 *   - "struct dsc$descriptor *" is a 32-bit string, for STR$ and for the
 *     routines of this file;
 *   - "struct dsc64$descriptor *" is 64-bit data, for the dsc64_ routines
 *     below and the accessors of dscacc.h (rd_le32, wr_set ...). They read
 *     its fields themselves (or through
 *     STR$ANALYZE_SDESC_64, the one vmsrt routine that takes the 64-bit
 *     form, and verifies the marks);
 *   - the compiler refuses to pass one for the other. A piece of 64-bit
 *     data that is a string value becomes a 32-bit view through
 *     dsc64_text, and a string becomes 64-bit data through dsc64_of.
 * What STR$ does for strings, the dsc64_ routines below do for data:
 * dsc64_find for STR$POSITION, dsc64_eq for STR$COMPARE_EQL, dsc64_part
 * for a substring.
 *
 * Whose memory. A 64-bit string this program allocates comes from
 * LIB$GET_VM_64 in a zone and goes back through LIB$FREE_VM_64 - never from
 * the C library, and not from STR$ either, whose strings end at a word. The
 * reasons are the ones given for all memory above: vmsrt puts a checked
 * header and trailer around each block and verifies the zone (with
 * VRT_VM_CHECK=full at every call), so a write past the end of a block is
 * found by the allocator instead of quietly changing the neighbour; and a
 * zone goes back as a whole, so the blocks of a context cannot outlive
 * it. Such a string is class S, not
 * class D: class D says "STR$ owns this", and STR$ checks a class D source
 * against ITS zone (and would refuse ours); class S says "the caller manages
 * the memory", which is the case - the owner frees it with the zone and
 * the length it was allocated with, both of which dsc64_free1 takes.
 *
 * Memory that is not ours (a socket address of nginx's, a word of the
 * command line) gets a class S view and is never freed through it. */

/* a byte array as a 64-bit string constant - the form of $DESCRIPTOR64 for
 * data that is not a C literal: every byte of the array counts */
#define $DESCRIPTOR64_A(name, array) \
    struct dsc64$descriptor name = { 1, DSC$K_DTYPE_T, DSC$K_CLASS_S, -1, \
                                     sizeof(array), (char *) (array) }

/* "no such position" of dsc64_find */
#define DSC64_NONE UINT64_MAX

/* an empty 64-bit string, for variables and structure members before they
 * are given a view or memory */
void dsc64_init(struct dsc64$descriptor *d);

/* View of n bytes at p. SS$_NORMAL, or STR$_STRTOOLON - the view is then
 * empty - for a null pointer with a non-zero length. The ONE place an
 * address and a length are put together: where memory enters the program
 * (a block just read, an array, an API's answer). */
unsigned int dsc64_view(struct dsc64$descriptor *v, const void *p, size_t n);

/* View of a 32-bit string - for passing a string to a routine that takes
 * data of any length. Reads class S, D and Z strings, the classes used
 * here. */
void dsc64_of(struct dsc64$descriptor *v, const struct dsc$descriptor *s);

/* View of len bytes of s from byte offset off (0-based); both are clamped
 * to s, so the view never reaches outside it. */
void dsc64_part(struct dsc64$descriptor *v, const struct dsc64$descriptor *s, uint64_t off, uint64_t len);

/* The same as a 32-bit view, for a piece that is a string value (a name, a
 * number, a key) and goes on to STR$ or the routines here. off and len are
 * clamped to s; SS$_NORMAL, or STR$_STRTOOLON with an empty view when the
 * piece is longer than a 32-bit descriptor holds. */
unsigned int dsc64_text(struct dsc$descriptor *v, const struct dsc64$descriptor *s, uint64_t off, uint64_t len);

/* View of NUL-terminated text an API handed over that knows no lengths,
 * without the NUL. The text is measured here, once - there is no other way to learn its length -
 * and from then on its length travels with it. A null pointer gives an
 * empty view. */
void dsc64_from_z(struct dsc64$descriptor *v, const char *z);

/* 0-based offset of the first occurrence of what in s at or after offset
 * from, or DSC64_NONE - what STR$POSITION does for a 32-bit string. An
 * empty "what" is found at from, as STR$POSITION finds it; from past the
 * end finds nothing. */
uint64_t dsc64_find(const struct dsc64$descriptor *s, uint64_t from, const struct dsc$descriptor *what);

/* 1 if a and b have the same length and bytes - what STR$COMPARE_EQL == 0
 * says of two 32-bit strings */
int dsc64_eq(const struct dsc64$descriptor *a, const struct dsc64$descriptor *b);

/* Copy n bytes of s from offset off into dst. 1, or 0 - with dst untouched -
 * if s does not have them. For reading a fixed-size field (a header, a
 * number) out of data from outside; the check is here, so no caller reads
 * past the end by miscounting. */
int dsc64_get(void *dst, size_t n, const struct dsc64$descriptor *s, uint64_t off);

/* Store the bytes of src into dst from offset off, inside dst's length:
 * nothing grows. 1, or 0 with dst untouched if src does not fit there. dst
 * must be memory that may be written: dsc64_get1's, or a view of a block the
 * caller owns - never a constant. */
int dsc64_put(struct dsc64$descriptor *dst, uint64_t off, const struct dsc64$descriptor *src);

/* Fill s with the byte c - zeros before a secret's memory goes back to
 * its zone, which does not clear what it frees, or before a block that was
 * just allocated is used. */
void dsc64_fill(struct dsc64$descriptor *s, unsigned char c);

/* An owned 64-bit string of n bytes (n > 0) from LIB$GET_VM_64 in the zone;
 * the bytes are not initialised. A condition value: SS$_NORMAL, or the
 * status of LIB$GET_VM_64 - d is then empty. d must be empty before (init,
 * or freed): a string that still has memory is not overwritten, because
 * that would lose the block (LIB$_BADBLOADR is returned instead). */
unsigned int dsc64_get1(struct dsc64$descriptor *d, uint64_t n, unsigned int zone);

/* Gives the memory of dsc64_get1 back to the zone it came from, with the
 * length it was allocated with (LIB$FREE_VM_64 checks both against the
 * block's header), and empties d. An empty d is left alone, so clean-up
 * code need not test. Only for dsc64_get1's strings - never a view. */
unsigned int dsc64_free1(struct dsc64$descriptor *d, unsigned int zone);

/* zone memory: LIB$GET_VM / LIB$FREE_VM, NULL on failure. The size is kept
 * in front of the block, because LIB$FREE_VM needs it back. zfree of a
 * block freed before, overrun, or not from the zone is a program error and
 * ends the process (%DSC-F-BUGCHECK); zfree(zone, NULL) does nothing.  */
void *zalloc(unsigned int zone, size_t n);
void  zfree(unsigned int zone, void *p);

/* ---- checked descriptor parameters (coding standard 15) -------------------
 * Every function that takes a descriptor checks it at its head, before it
 * reads a field of it: its class, its data type and its length.
 *
 *   DSC_IN(d)       a string (32-bit) the function reads, or a class D
 *                   string it fills: d must be valid
 *   DSC64_IN(d)     the same for 64-bit data
 *   DSC_IN_OPT(d), DSC64_IN_OPT(d)
 *                   the same where the function accepts NULL for "none"
 *
 * A descriptor the function only receives - an uninitialised variable of
 * the caller that it makes into a view (dsc_view, dsc64_part, ...) - is an
 * output and is not checked: it has nothing to be valid yet. The header of
 * each function says which of its descriptors are which (IN, OUT, IN/OUT).
 *
 * Valid is:
 *   32-bit   data type T; class S, or class D. Class S: a length without a
 *            pointer is invalid. Class D: no pointer and length 0, or a
 *            pointer to a live string of STR$'s zone (STR$ANALYZE_SDESC
 *            checks the block's header and trailer).
 *   64-bit   the two marks of the form (MBO 1, MBMO -1), data type T,
 *            class S; a length without a pointer is invalid, and so is a
 *            length that would reach past the end of the address space.
 * Nothing else is a string of this program: a descriptor of another class
 * or type, a zeroed one, or a 64-bit one handed in where a string is
 * expected, is a fault of the caller.
 *
 * WHY a fault ends the process. An invalid descriptor is a bug or damaged
 * memory; nothing the function could return would make the result right,
 * and going on reads or writes through a length or a pointer that are not
 * what they claim. On OpenVMS the STR$ facility signals STR$_ILLSTRCLA for
 * such a descriptor, and an unhandled severe condition prints a traceback
 * and ends the image. dsc_fatal does the same: it writes what the
 * descriptor holds and the call stack (module and offset of every frame,
 * innermost first) and stops the process with a trap (a core dump where
 * they are kept).
 *
 * Where the report goes: to the output set with dsc_set_fatal_output,
 * line by line - a program with a log of its own sets that -, and to the
 * standard error stream when nothing was set. */
#define DSC_NORETURN __attribute__((noreturn))

int dsc_ok(const struct dsc$descriptor *d);
int dsc64_ok(const struct dsc64$descriptor *d);

/* where the lines of a report go; NULL: the standard error stream */
typedef void (*dsc_fatal_fn)(const struct dsc$descriptor *line);
void dsc_set_fatal_output(dsc_fatal_fn out);

/* The report and the end of the process. where: "file:line: parameter",
 * a constant the macros below make; d: the descriptor as it was passed;
 * bits: 32 or 64, the form the function expected. Does not return. */
DSC_NORETURN void dsc_fatal(const struct dsc$descriptor *where, const void *d, int bits);

/* A segmentation fault gets the same kind of report: SIGSEGV or SIGBUS.
 * Its first line, "%DSC-F-ACCVIO, access violation: write to 0x...,
 * instruction at module+0x...", says what the instruction did to which
 * address and where the instruction is; the -DSC-I-FRAME lines are the
 * faulting thread's stack from that instruction on. Then the process ends
 * as it would have without the report - by the signal's default action
 * (a core dump). Nothing is caught and survived: a write into a
 * guard page behind a zone's memory (vmsrt: every mapping it makes is
 * followed by one that allows no access) is a fault like any other, and
 * the report is there to find it. The lines are built without STR$ - the
 * fault may have come while this thread held a zone's lock - and go to
 * the output of dsc_set_fatal_output; should that output wait for such a
 * lock, the process is ended after ten seconds all the same.
 * dsc_fault_init sets the report up (the signal handlers); a program
 * calls it at its start - the nginx module when a worker starts - and
 * again after starting a library that sets handlers
 * of its own. */
void dsc_fault_init(void);

/* the place of a check as one string literal: "src/x.c:123: name" */
#define DSC__STR(x) #x
#define DSC__LINE(x) DSC__STR(x)
#define DSC__FAIL(d, bits)                                                              \
    do {                                                                                \
        static const $DESCRIPTOR(dsc__where, __FILE__ ":" DSC__LINE(__LINE__) ": " #d); \
        dsc_fatal(&dsc__where, (const void *) (d), (bits));                             \
    } while (0)

#define DSC_IN(d)        do { if (!dsc_ok(d)) DSC__FAIL(d, 32); } while (0)
#define DSC_IN_OPT(d)    do { if ((d) && !dsc_ok(d)) DSC__FAIL(d, 32); } while (0)
#define DSC64_IN(d)      do { if (!dsc64_ok(d)) DSC__FAIL(d, 64); } while (0)
#define DSC64_IN_OPT(d)  do { if ((d) && !dsc64_ok(d)) DSC__FAIL(d, 64); } while (0)

/* ---- control blocks ------------------------------------------------------
 *
 * A descriptor is valid from the line that declares it: $DESCRIPTOR_D
 * makes an empty class D string there. A structure that holds descriptors
 * is not - C gives a local variable no value until somebody assigns one -
 * and until its _init routine has run, its descriptors are whatever the
 * stack held. A routine that frees or fills such a structure before that
 * hands STR$ garbage - which the STR$ checks find only when the garbage
 * happens not to look like a class D descriptor.
 *
 * OpenVMS has the answer in RMS: the FAB, the RAB, the NAM are control
 * blocks that begin with their block id (FAB$B_BID) and their block length
 * (FAB$B_BLN), set by the FAB's initialiser (cc$rms_fab, $FAB), and every
 * RMS service looks at both before it touches the block - a block that is
 * not what it claims is refused (RMS$_FAB, RMS$_BLN) before anything is
 * read through it. Here a structure that holds descriptors or other
 * control blocks is a control block in the same way:
 *
 *   - its first member is a blk_head: the block id (one of BLK$K_... below,
 *     the same for every block of that type) and the block length (sizeof
 *     the structure);
 *   - its _init routine sets the head first (blk_init), before the
 *     descriptors it holds are made empty;
 *   - every routine it is passed to checks the head before anything else
 *     (BLK_IN, BLK_IN_OPT - written at the head of each function by
 *     standards/tools/fnheader.py, as DSC_IN is; a routine that makes the
 *     block, is the one that does not check, and an array of blocks is
 *     checked element by element where an element is used);
 *   - a local variable of such a type goes through its _init routine
 *     before any other statement uses it (standards/test/check_dsc.py);
 *   - a block that is given back has its head zeroed first,
 *     so that a pointer to it that somebody kept fails the next check.
 *
 * A head that is wrong is a program error, as an illegal descriptor class
 * is (CODING-STANDARDS.md, rule 15): the block was never initialised, has
 * been overwritten, or is a block of another type, and nothing the routine
 * could do with it would be right. blk_fatal writes "%DSC-F-BADBLK" with
 * what the head holds and what it should hold, and the call stack, and
 * stops the process (dsc_fatal says how). OpenVMS returns RMS$_FAB to a
 * program that can still decide; here there is no such program - the
 * caller is this one, and the error is in its code.
 *
 * Why the length too: an id alone is two bytes that stack garbage matches
 * once in 65536; with the "must be zero" half and the length, which only
 * a block of exactly that type has, eight bytes have to agree - and the
 * test builds' pattern for uninitialised memory (0xFE...) never makes the
 * zero half. */
typedef struct blk_head {
    uint16_t bid;            /* block id, BLK$K_<type>                 */
    uint16_t mbz;            /* must be zero                           */
    uint32_t bln;            /* block length: sizeof the structure     */
} blk_head;

/* The block ids, one for each type of control block. Never 0: a head of
 * zeros - a static block nobody initialised - is no block.
 * The ids are split in two ranges:
 *   1 .. 255         kept for the types of a library that is shared by
 *                    several programs; this project has none there;
 *   BLK$K_PROGRAM .. the program's own types, numbered from BLK$K_PROGRAM
 *                    on by the source that defines them. This project
 *                    has none: no structure of the nginx module holds a
 *                    descriptor.
 * Why two ranges: a shared library and the programs built on it each have
 * control blocks. Two lists that both counted from 1 would give two types
 * the same id, and a block of one type would pass the check of the other
 * wherever the two met. Each type names its own id as <type>_BID, which
 * the macros below find by the type's name. */
enum {
    BLK$K_PROGRAM = 256  /* the first id of a program's own types */
};

/* the head of a new block: what it is and how long; mbz zero */
void blk_init(blk_head *h, unsigned int bid, size_t bln);
/* 1 if h is the head of a block of id bid and length bln */
int blk_ok(const blk_head *h, unsigned int bid, size_t bln);
/* The report and the end of the process (see above). where: "file:line:
 * parameter", a constant the macros make; h: the head as it was passed;
 * bid, bln: what it should have held. Does not return. */
DSC_NORETURN void blk_fatal(const struct dsc$descriptor *where, const blk_head *h, unsigned int bid, size_t bln);

/* ---- a program error that is no descriptor and no block -----------------
 * A broken invariant of the code itself - an algorithm id no table knows, an
 * output of the wrong size for what the caller asked, a state that cannot
 * occur if the code is right - is a program error like an invalid
 * descriptor (CODING-STANDARDS.md, rules 15 and 20, and "Program errors
 * and data errors" there): it is not handled, and nothing is returned for a
 * caller to decide on. dsc_bugcheck writes "%DSC-F-BUGCHECK, program error
 * at file:line: why" and the call stack, and stops the process as dsc_fatal
 * does. The name is OpenVMS's: SS$_BUGCHECK is the condition of a check
 * inside the system that found something that cannot be.
 * Data errors - what a client sends, a word of the configuration that
 * is not what it should be -
 * never come here: they are returned as a status. */
DSC_NORETURN void dsc_bugcheck(const struct dsc$descriptor *where, const struct dsc$descriptor *why);

/* cond true means the code is wrong: PROGRAM_ERROR_IF(i >= BT_LEAF_CAP, "an
 * entry that a leaf has no room for"). why is a string literal. */
#define PROGRAM_ERROR_IF(cond, why)                                                         \
    do {                                                                                    \
        if (cond) {                                                                         \
            static const $DESCRIPTOR(pe__where, __FILE__ ":" DSC__LINE(__LINE__));          \
            static const $DESCRIPTOR(pe__why, why);                                         \
            dsc_bugcheck(&pe__where, &pe__why);                                             \
        }                                                                                   \
    } while (0)

#define BLK__FAIL(b, type)                                                                \
    do {                                                                                  \
        static const $DESCRIPTOR(blk__where, __FILE__ ":" DSC__LINE(__LINE__) ": " #b);   \
        blk_fatal(&blk__where, (b) ? &(b)->blk : (const blk_head *) 0, type##_BID,       \
                  sizeof(type));                                                          \
    } while (0)

/* b: a pointer to a block of the named type - BLK_IN(c, my_ctx) */
#define BLK_IN(b, type)      do { if (!(b) || !blk_ok(&(b)->blk, type##_BID, sizeof(type))) BLK__FAIL(b, type); } \
                             while (0)
#define BLK_IN_OPT(b, type)  do { if ((b) && !blk_ok(&(b)->blk, type##_BID, sizeof(type))) BLK__FAIL(b, type); } \
                             while (0)

#endif
