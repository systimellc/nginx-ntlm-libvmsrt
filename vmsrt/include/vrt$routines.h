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
 * vrt$routines.h - VMSRT extensions (facility VRT$)
 *
 * Routines that have no OpenVMS counterpart but are needed to work
 * consistently with descriptors on Linux: building, addressing, slicing
 * and copying contiguous (CLASS_A) and non-contiguous (CLASS_NCA) arrays,
 * allocating them in named zones, and inspecting the runtime state.
 */
#ifndef __VRT_ROUTINES_LOADED
#define __VRT_ROUTINES_LOADED 1

#include <stdint.h>
#include "descrip.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- array descriptors --------------------------------------------- */
typedef unsigned int (*vrt$array_cb)(char *element, const int *subscripts,
                                     void *user_arg);

/* Build an array descriptor (storage DSC$K_A_SIZE(dimct) bytes).
 * class_code DSC$K_CLASS_A (multipliers) or DSC$K_CLASS_NCA (strides);
 * column_major != 0 stores by columns (FORTRAN order).                */
unsigned int vrt$array_init(void *descriptor, unsigned int class_code,
                            unsigned int dtype, unsigned int element_length,
                            char *base, unsigned int dimct,
                            const int *lower_bounds, const int *upper_bounds,
                            int column_major);
unsigned int vrt$array_elem(const void *descriptor, const int *subscripts,
                            char **element_address);
unsigned int vrt$array_bounds(const void *descriptor, unsigned int dimension,
                              int *lower_bound, int *upper_bound);
unsigned int vrt$array_count(const void *descriptor, uint64_t *element_count);
unsigned int vrt$array_iterate(const void *descriptor, vrt$array_cb callback,
                               void *user_arg);
/* Strided view (lo..hi step) of an A or NCA array as NCA descriptor;
 * step may be negative (reversed).                                    */
unsigned int vrt$array_section(void *nca_descriptor, const void *source,
                               const int *lo, const int *hi, const int *step);
/* Element-wise copy in subscript order; counts and lengths must match */
unsigned int vrt$array_copy(void *destination, const void *source);
/* Allocate descriptor and data (contiguous, CLASS_A) in a zone        */
unsigned int vrt$array_alloc(const unsigned int *zone_id, unsigned int dtype,
                             unsigned int element_length, unsigned int dimct,
                             const int *lower_bounds, const int *upper_bounds,
                             int column_major,
                             struct dsc$descriptor_a **descriptor);
unsigned int vrt$array_free(const unsigned int *zone_id,
                            struct dsc$descriptor_a *descriptor);

/* ---- zones -------------------------------------------------------- */
/* Asks the kernel (/proc/self/maps) whether every area of the zone and
 * its control block is mapped read/write without execute permission, the
 * areas with the zone name, and is followed by a guard page that allows
 * no access. SS$_NORMAL, or SS$_ABORT if one of them is not as it was
 * made.                                                                */
unsigned int vrt$zone_check_nx(const unsigned int *zone_id);
/* Verify header and trailer of one allocated block (base_address is
 * the address of the pointer, as for LIB$FREE_VM). LIB$_BADTAGVAL if
 * the block or a neighbour is damaged.                                 */
unsigned int vrt$vm_check(const void *base_address, const unsigned int *zone_id);
/* Zone usage counters */
unsigned int vrt$zone_stats(const unsigned int *zone_id,
                            uint64_t *bytes_mapped, uint64_t *bytes_in_use,
                            uint64_t *blocks_in_use);

/* ---- program errors ------------------------------------------------ */
/* A descriptor that is not what a routine takes - a class or a data type
 * it does not read, a length without a pointer, a dynamic string whose
 * block is damaged or is not STR$'s, a varying string longer than its
 * maximum - and a required argument that is missing are not errors of the
 * data a program works on. They are errors of the PROGRAM: no status would
 * make it right, and going on would act on memory nobody can vouch for.
 * So VMSRT does not answer them with a status. It writes a report and ENDS
 * THE PROCESS, where the error is found, so that the call stack and a dump
 * show the code to be fixed. (On OpenVMS these conditions are signalled;
 * with no handler the image ends with a traceback.)
 *
 * The report: a first line in the form of an OpenVMS message - the
 * condition, its text, the routine, what is wrong ("%STR-F-ILLSTRCLA,
 * illegal string class - STR$COPY_DX: the class is no string class") -,
 * the fields of the descriptor, and the call stack. By default it goes to
 * the standard error stream, and the process ends with abort (a core dump
 * where they are enabled).
 *
 * A program that has a report of its own - a service that writes a log -
 * sets it here. The handler gets the first line, the descriptor (NULL if
 * the error is no descriptor) and its form (32 or 64; 0 when there is no
 * descriptor to show). It writes the report and ends the process; it must
 * not return - if it does, VMSRT ends the process all the same. NULL sets
 * the default back.                                                      */
typedef void (*vrt$fatal_handler)(const struct dsc$descriptor *first_line,
                                  const void *descriptor, int bits);
void         vrt$set_fatal_handler(vrt$fatal_handler handler);
/* Whether the STR$ routines can read the string d describes: SS$_NORMAL,
 * or the condition they would end the process with. This routine itself
 * never ends the process: it is for a program that checks a descriptor
 * before it uses it and reports a bad one in its own way.               */
unsigned int vrt$str_check(const struct dsc$descriptor *d);

#ifdef __cplusplus
}
#endif

#ifndef VRT$BUILD
#define VRT$ARRAY_INIT     vrt$array_init
#define VRT$ARRAY_ELEM     vrt$array_elem
#define VRT$ARRAY_BOUNDS   vrt$array_bounds
#define VRT$ARRAY_COUNT    vrt$array_count
#define VRT$ARRAY_ITERATE  vrt$array_iterate
#define VRT$ARRAY_SECTION  vrt$array_section
#define VRT$ARRAY_COPY     vrt$array_copy
#define VRT$ARRAY_ALLOC    vrt$array_alloc
#define VRT$ARRAY_FREE     vrt$array_free
#define VRT$ZONE_CHECK_NX  vrt$zone_check_nx
#define VRT$ZONE_STATS     vrt$zone_stats
#define VRT$VM_CHECK       vrt$vm_check
#define VRT$SET_FATAL_HANDLER vrt$set_fatal_handler
#define VRT$STR_CHECK      vrt$str_check
#endif

#endif
