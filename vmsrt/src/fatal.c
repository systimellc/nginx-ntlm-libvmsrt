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
 * fatal.c - the report of a program error, and the end of the process
 *
 * A source of its own, not a part of vm_zone.c: every routine that finds a
 * program error (movc.c's LIB$MOVC5_64, str.c, descrip.c) calls
 * vrt$$fatal, and a program that links one of them must not have to link
 * the zone allocator for it: a program that links movc.c alone, for
 * LIB$MOVC5_64, did not link at all while the report was in vm_zone.c.
 * This source needs nothing of VMSRT's other sources but the byte moves of
 * movc.c - the report is built in fixed buffers and allocates nothing
 * (below) - and nothing of the system but a write to the standard error
 * stream, the call stack and the way the process ends.
 *
 * The lines of text. A message is put together here, byte by byte, in a
 * line of fixed size (vrt$$line: its text, its numbers in decimal or
 * hexadecimal), and handed to the system as it stands (write). No routine
 * of the C library formats, parses or buffers anything for VMSRT: fprintf,
 * snprintf and vsnprintf are string routines of exactly the kind this
 * library exists to replace, with a buffer of the C library's heap behind
 * the stream. vm_zone.c builds its lines with the routines below as well,
 * so there is one place where a number becomes text. Every call into the system that is left stands in calls.txt with
 * its reason, and "make check-syms" fails for any other.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE        /* dladdr (dlfcn.h): the names in the call stack of a report */
#endif
#include "vrt_int.h"

#include <stdlib.h>         /* abort */
#include <errno.h>
#include <unistd.h>         /* write */

#include <dlfcn.h>
#include <unwind.h>

/* ---- program errors: the report, and the end of the process ---------- */

/*
 * A descriptor that is not what a routine takes, a required argument that
 * is missing: errors of the PROGRAM, not of the data it works on
 * (vrt$routines.h, "program errors"). They are not answered with a status;
 * vrt$$fatal reports them and ends the process where they are found, so
 * that the call stack and a dump point at the code to be fixed.
 *
 * The report is built in place, in fixed buffers: it allocates nothing. A
 * report that asked a zone for memory would ask STR$'s zone - and a
 * damaged string of that zone may be the very error being reported.
 */
static vrt$fatal_handler g_fatal_handler;    /* the program's report; NULL: the one below */
static int               g_fatal_entered;    /* a second error during a report ends at once */

/* one line of the report: vrt$$line (vrt_int.h, "a line of text") */

/*
* Function: vrt$$line_text
*
* Description: Appends the text t (terminated by a NUL) to the line l, as much
*              of it as still fits; the rest of a line that is too long is cut.
*
* Parameters:
*
*       Parameter  Datatype     const/volatile  Input/Output/Both
*       l          vrt$$line *  -               IN/OUT
*       t          char *       const           IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: a line of the report of a program error
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*   2026-12-27  Bruli       Claude       0.5.1: no longer static (was fl_text): vm_zone.c builds its lines with it too, in place of snprintf
*
* Copyright: (C) Bruli, 2026
*
*/
void vrt$$line_text(vrt$$line *l, const char *t)
{
    size_t k = vrt$$strlen(t), room = sizeof l->b - l->n;
    if (k > room) k = room;
    vrt$$move(l->b + l->n, t, k);
    l->n += k;
}

/*
* Function: line_digits
*
* Description: Appends the digits of v to the line l: hexadecimal (upper case)
*              with hex set, decimal otherwise, and at least min of them (zeros
*              in front). The digits are formed here: VMSRT uses no formatting
*              routine of the C library. Only these two bases exist, chosen by
*              a flag and not by a number, so that no caller can ask for a base
*              the digit table does not have.
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       l          vrt$$line *   -               IN/OUT
*       v          uint64_t      -               IN
*       hex        int           -               IN
*       min        unsigned int  -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: a number in a line of the report (as fl_num)
*   2026-12-27  Bruli       Claude       0.5.1: the digits apart from the "0x", with a least number of them, for the lines of LIB$SHOW_VM_ZONE
*
* Copyright: (C) Bruli, 2026
*
*/
static void line_digits(vrt$$line *l, uint64_t v, int hex, unsigned int min)
{
    /* 64 bits are at most 20 decimal digits; min is held to what d takes */
    char d[24];
    size_t k = sizeof d;
    unsigned int base = hex ? 16 : 10;
    if (min > sizeof d) min = sizeof d;
    /* Zeros first, with VMSRT's own fill: the digits are written over them
     * from the right, and the zeros a least number of digits needs in
     * front are then there already. (A loop that stored '0' byte by byte
     * was what this stood as for an hour: clang turned it into a call of
     * memset, and the check of the linked module said so.) */
    vrt$$fill(d, '0', sizeof d);
    /* the digits from the right end of d, the last one first - at least
     * one, so 0 is written as 0 */
    do {
        d[--k] = "0123456789ABCDEF"[v % base];
        v /= base;
    } while (v != 0);
    if (sizeof d - k < min) k = sizeof d - min;
    /* into the line, as many as still fit */
    while (k < sizeof d && l->n < sizeof l->b) l->b[l->n++] = d[k++];
}

/*
* Function: vrt$$line_num
*
* Description: Appends v to the line l: in decimal for base 10, otherwise as 0x
*              and hexadecimal digits (no leading zeros).
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       l          vrt$$line *   -               IN/OUT
*       v          uint64_t      -               IN
*       base       unsigned int  -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: a number in a line of the report
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*   2026-12-27  Bruli       Claude       0.5.1: no longer static (was fl_num), for vm_zone.c; the digits in line_digits
*
* Copyright: (C) Bruli, 2026
*
*/
void vrt$$line_num(vrt$$line *l, uint64_t v, unsigned int base)
{
    if (base != 10) vrt$$line_text(l, "0x");
    line_digits(l, v, base != 10, 1);
}

/*
* Function: vrt$$line_hex
*
* Description: Appends v to the line l in hexadecimal digits alone, at least
*              digits of them: the form OpenVMS writes after %X (flags %X0F).
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       l          vrt$$line *   -               IN/OUT
*       v          uint64_t      -               IN
*       digits     unsigned int  -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.1: new, for the flags in a line of LIB$SHOW_VM_ZONE (was "%02X" of vsnprintf)
*
* Copyright: (C) Bruli, 2026
*
*/
void vrt$$line_hex(vrt$$line *l, uint64_t v, unsigned int digits)
{
    line_digits(l, v, 1, digits);
}

/*
* Function: fl_condition
*
* Description: Appends the condition c to the line l in the form of an OpenVMS
*              message: facility, severity F (the process ends), name and text
*              - "%STR-F-ILLSTRCLA, illegal string class". The table holds the
*              conditions VMSRT ends a process with; another is written with
*              its value.
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       l          vrt$$line *   -               IN/OUT
*       c          unsigned int  -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: the first words of the report, as OpenVMS writes a message
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*
* Copyright: (C) Bruli, 2026
*
*/
static void fl_condition(vrt$$line *l, unsigned int c)
{
    static const struct {
        unsigned int cond;
        const char  *text;
    } k_known[] = {
        { STR$_ILLSTRCLA,  "%STR-F-ILLSTRCLA, illegal string class" },
        { STR$_WRONUMARG,  "%STR-F-WRONUMARG, wrong number of arguments" },
        { LIB$_INVSTRDES,  "%LIB-F-INVSTRDES, invalid string descriptor" },
        { LIB$_BADBLOADR,  "%LIB-F-BADBLOADR, bad block address" },
        { LIB$_BADBLOSIZ,  "%LIB-F-BADBLOSIZ, bad block size" },
        { LIB$_BADTAGVAL,  "%LIB-F-BADTAGVAL, bad tag value" },
        { SS$_ACCVIO,      "%SYSTEM-F-ACCVIO, access violation" },
        { SS$_BADPARAM,    "%SYSTEM-F-BADPARAM, bad parameter value" },
        { SS$_UNSUPPORTED, "%SYSTEM-F-UNSUPPORTED, unsupported operation or function" },
    };
    size_t i = 0, n = sizeof k_known / sizeof k_known[0];
    while (i < n && k_known[i].cond != c) i++;
    if (i < n) {
        vrt$$line_text(l, k_known[i].text);
    } else {
        vrt$$line_text(l, "%VRT-F-FATAL, condition ");
        vrt$$line_num(l, c, 16);
    }
}

/*
* Function: vrt$$line_write
*
* Description: Writes the line l and a line end to the file descriptor fd (2:
*              the standard error stream) with the system call, in one piece,
*              so that lines of two threads or processes do not run into each
*              other. Nothing between the line and the system: no stream of the
*              C library, whose buffer comes from its heap and whose lock the
*              thread that is being reported on may hold.
*
*              A write the system interrupted is taken up again; one it refuses
*              ends the attempt - there is nobody to report that to. The number
*              of attempts is bounded, so that a descriptor that takes nothing
*              cannot hold the end of the process up.
*
* Parameters:
*
*       Parameter  Datatype     const/volatile  Input/Output/Both
*       l          vrt$$line *  const           IN
*       fd         int          -               IN
*
* Side effects: Writes files, pipes or devices (write).
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: a line of the default report
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*   2026-12-27  Bruli       Claude       0.5.1: write(2) in place of fprintf(stderr), and for any descriptor (was fl_out): no C library between VMSRT and the system
*
* Copyright: (C) Bruli, 2026
*
*/
void vrt$$line_write(const vrt$$line *l, int fd)
{
    char out[sizeof l->b + 1];
    size_t n = l->n < sizeof l->b ? l->n : sizeof l->b, done = 0;
    int left = 16;
    vrt$$move(out, l->b, n);
    out[n++] = '\n';
    while (done < n && left-- > 0) {
        ssize_t w = write(fd, out + done, n - done);
        if (w > 0) done += (size_t) w;
        else if (w < 0 && errno != EINTR) left = 0;
    }
}

/*
* Function: report_fields
*
* Description: The fields of the descriptor d, of the form bits (32 or 64), in
*              a line of the default report - as they are, whatever they hold.
*              With bits 0 there is no descriptor to show (a missing argument),
*              and no line.
*
* Parameters:
*
*       Parameter  Datatype  const/volatile  Input/Output/Both
*       d          void *    const           IN
*       bits       int       -               IN
*
* Side effects: Through vrt$$line_write: writes files, pipes or devices.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: the descriptor in the report of a program error
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*
* Copyright: (C) Bruli, 2026
*
*/
static void report_fields(const void *d, int bits)
{
    vrt$$line l;
    l.n = 0;
    if (bits != 0 && !d) {
        vrt$$line_text(&l, "-VRT-I-FIELDS, no descriptor: the pointer to it is NULL");
    } else if (bits == 64) {
        const struct dsc64$descriptor *q = (const struct dsc64$descriptor *) d;
        vrt$$line_text(&l, "-VRT-I-FIELDS, a 64-bit descriptor: mbo ");
        vrt$$line_num(&l, q->dsc64$w_mbo, 10);
        vrt$$line_text(&l, ", mbmo ");
        vrt$$line_num(&l, (uint32_t) q->dsc64$l_mbmo, 16);
        vrt$$line_text(&l, ", length ");
        vrt$$line_num(&l, q->dsc64$q_length, 10);
        vrt$$line_text(&l, ", dtype ");
        vrt$$line_num(&l, q->dsc64$b_dtype, 10);
        vrt$$line_text(&l, ", class ");
        vrt$$line_num(&l, q->dsc64$b_class, 10);
        vrt$$line_text(&l, ", pointer ");
        vrt$$line_num(&l, (uint64_t) (uintptr_t) q->dsc64$pq_pointer, 16);
    } else if (bits != 0) {
        const struct dsc$descriptor *s = (const struct dsc$descriptor *) d;
        vrt$$line_text(&l, "-VRT-I-FIELDS, length ");
        vrt$$line_num(&l, s->dsc$w_length, 10);
        vrt$$line_text(&l, ", dtype ");
        vrt$$line_num(&l, s->dsc$b_dtype, 10);
        vrt$$line_text(&l, ", class ");
        vrt$$line_num(&l, s->dsc$b_class, 10);
        vrt$$line_text(&l, ", pointer ");
        vrt$$line_num(&l, (uint64_t) (uintptr_t) s->dsc$a_pointer, 16);
    }
    if (l.n) vrt$$line_write(&l, 2);
}

/* the return addresses of the call stack, innermost first */
typedef struct {
    void        *ip[48];
    unsigned int n;
} stack_ips;

/*
* Function: stack_one
*
* Description: Called by _Unwind_Backtrace for each frame of the call stack:
*              keeps its return address in the stack_ips at arg, and ends the
*              walk when there is no room for more.
*
* Parameters:
*
*       Parameter  Datatype           const/volatile  Input/Output/Both
*       ctx        _Unwind_Context *  -               IN/OUT
*       arg        void *             -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: the call stack of the report of a program error
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*
* Copyright: (C) Bruli, 2026
*
*/
static _Unwind_Reason_Code stack_one(struct _Unwind_Context *ctx, void *arg)
{
    stack_ips *s = (stack_ips *) arg;
    _Unwind_Reason_Code r = _URC_END_OF_STACK;
    if (s->n < sizeof s->ip / sizeof s->ip[0]) {
        s->ip[s->n++] = (void *) _Unwind_GetIP(ctx);
        r = _URC_NO_REASON;
    }
    return r;
}

/*
* Function: report_stack
*
* Description: The call stack, in lines of the default report: each frame with
*              its address, the module and the offset in it, and the symbol
*              where there is one (an exported function; a static one shows as
*              module and offset, which addr2line turns into file and line).
*
* Parameters:
*
*       None
*
* Side effects: Through vrt$$line_write: writes files, pipes or devices.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: the call stack of the report of a program error
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*
* Copyright: (C) Bruli, 2026
*
*/
static void report_stack(void)
{
    stack_ips s;
    unsigned int i;
    s.n = 0;
    _Unwind_Backtrace(stack_one, &s);
    for (i = 0; i < s.n; i++) {
        vrt$$line l;
        Dl_info di;
        uint64_t ip = (uint64_t) (uintptr_t) s.ip[i];
        l.n = 0;
        vrt$$line_text(&l, "-VRT-I-FRAME, #");
        vrt$$line_num(&l, i, 10);
        vrt$$line_text(&l, " ");
        vrt$$line_num(&l, ip, 16);
        if (dladdr(s.ip[i], &di) && di.dli_fname) {
            /* the module by its name without the directories */
            const char *f = di.dli_fname, *base = f;
            while (*f) {
                if (*f == '/') base = f + 1;
                f++;
            }
            vrt$$line_text(&l, " ");
            vrt$$line_text(&l, base);
            vrt$$line_text(&l, "+");
            vrt$$line_num(&l, ip - (uint64_t) (uintptr_t) di.dli_fbase, 16);
            if (di.dli_sname && di.dli_saddr) {
                vrt$$line_text(&l, " (");
                vrt$$line_text(&l, di.dli_sname);
                vrt$$line_text(&l, "+");
                vrt$$line_num(&l, ip - (uint64_t) (uintptr_t) di.dli_saddr, 16);
                vrt$$line_text(&l, ")");
            }
        }
        vrt$$line_write(&l, 2);
    }
}

/*
* Function: end_process
*
* Description: Ends the process after the report of a program error: abort,
*              SIGABRT, a core dump where they are enabled.
*
* Parameters:
*
*       None
*
* Side effects: Ends the process.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: the end of the process after a program error
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*
* Copyright: (C) Bruli, 2026
*
*/
VRT$NORETURN static void end_process(void)
{
    abort();
}

/*
* Function: vrt$set_fatal_handler
*
* Description: VRT$SET_FATAL_HANDLER: the program's own report of a program
*              error (vrt$routines.h, "program errors"); NULL: VMSRT's default
*              report.
*
* Parameters:
*
*       Parameter  Datatype           const/volatile  Input/Output/Both
*       handler    vrt$fatal_handler  -               IN
*
* Side effects: Changes g_fatal_handler.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: a program can report the program errors VMSRT finds in its own log
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*
* Copyright: (C) Bruli, 2026
*
*/
void vrt$set_fatal_handler(vrt$fatal_handler handler)
{
    __atomic_store_n(&g_fatal_handler, handler, __ATOMIC_RELEASE);
}

/*
* Function: vrt$$fatal
*
* Description: A program error found in the routine named routine: the
*              condition, what is wrong (why), and the descriptor d of the form
*              bits (32, 64, or 0 when the error is no descriptor). The first
*              line of the report is made here; the program's handler gets it
*              with the descriptor, or the default report writes it, the
*              descriptor's fields and the call stack to the standard error
*              stream. Then the process ends (end_process) - also if the
*              handler came back.
*
*              A second program error while the first is being reported - in
*              another thread, or in the handler itself - ends the process at
*              once: one report, the first error's.
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       routine    char *        const           IN
*       condition  unsigned int  -               IN
*       why        char *        const           IN
*       d          void *        const           IN
*       bits       int           -               IN
*
* Side effects: Changes g_fatal_entered.
*               Through end_process, report_fields, report_stack,
*               vrt$$line_write: writes files, pipes or devices; may end the
*               process.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-11  Bruli       Claude       New: the report and the end of the process for every program error
*   2026-12-12  Bruli       Claude       Moved from vm_zone.c into fatal.c: the wizard links movc.c without the zones
*
* Copyright: (C) Bruli, 2026
*
*/
void vrt$$fatal(const char *routine, unsigned int condition, const char *why, const void *d, int bits)
{
    vrt$fatal_handler h = __atomic_load_n(&g_fatal_handler, __ATOMIC_ACQUIRE);
    struct dsc$descriptor first;
    vrt$$line l;
    if (__atomic_exchange_n(&g_fatal_entered, 1, __ATOMIC_ACQ_REL)) end_process();
    l.n = 0;
    fl_condition(&l, condition);
    vrt$$line_text(&l, " - ");
    vrt$$line_text(&l, routine);
    vrt$$line_text(&l, ": ");
    vrt$$line_text(&l, why);
    first.dsc$w_length = (unsigned short) l.n;
    first.dsc$b_dtype = DSC$K_DTYPE_T;
    first.dsc$b_class = DSC$K_CLASS_S;
    first.dsc$a_pointer = l.b;
    if (h) {
        h(&first, d, bits);
    } else {
        vrt$$line_write(&l, 2);
        report_fields(d, bits);
        report_stack();
    }
    end_process();
}
