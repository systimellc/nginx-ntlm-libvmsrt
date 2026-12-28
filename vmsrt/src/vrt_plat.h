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
 * vrt_plat.h - the thread primitives VMSRT (zones, descriptors, STR$)
 * uses, under names of its own: a mutex, one-time initialisation and
 * thread-local storage. Each wrapper is exactly one pthread call and
 * adds nothing to it:
 *
 *   vrt$$mutex   pthread_mutex_t with the default attributes - not
 *                recursive: a second lock by the thread that holds it
 *                deadlocks, so a lock-order bug shows at once
 *   vrt$$once    pthread_once
 *   VRT$TLS      __thread
 *
 * Why wrappers at all: the sources are written against these names, so
 * that what a platform gives stands in one place. One place calls pthreads
 * directly: the naming probe of vm_zone.c.
 *
 * Page mapping (mmap) and the random key are used only by vm_zone.c and
 * live there, next to the code that depends on their exact behaviour.
 */
#ifndef VRT_PLAT_H
#define VRT_PLAT_H

#include <pthread.h>

typedef pthread_mutex_t vrt$$mutex;
#define VRT$MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
/*
* Function: vrt$$mutex_init
*
* Description: Makes m an unlocked mutex (POSIX: pthread_mutex_init with
*              default attributes).
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       m          vrt$$mutex *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-05  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static inline void vrt$$mutex_init(vrt$$mutex *m)    { pthread_mutex_init(m, NULL); }
/*
* Function: vrt$$mutex_lock
*
* Description: Locks the mutex m, waiting until it is free (POSIX).
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       m          vrt$$mutex *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-05  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static inline void vrt$$mutex_lock(vrt$$mutex *m)    { pthread_mutex_lock(m); }
/*
* Function: vrt$$mutex_unlock
*
* Description: Unlocks the mutex m (POSIX).
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       m          vrt$$mutex *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-05  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static inline void vrt$$mutex_unlock(vrt$$mutex *m)  { pthread_mutex_unlock(m); }
/*
* Function: vrt$$mutex_destroy
*
* Description: Releases what the system holds for the mutex m (POSIX:
*              pthread_mutex_destroy).
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       m          vrt$$mutex *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-05  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static inline void vrt$$mutex_destroy(vrt$$mutex *m) { pthread_mutex_destroy(m); }

typedef pthread_once_t vrt$$once_t;
#define VRT$ONCE_INIT PTHREAD_ONCE_INIT
/*
* Function: vrt$$once
*
* Description: Runs fn once per process for the control word once, however many
*              threads ask (POSIX: pthread_once).
*
* Parameters:
*
*       Parameter  Datatype        const/volatile  Input/Output/Both
*       once       vrt$$once_t *   -               IN/OUT
*       fn         void (*)(void)  -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-05  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static inline void vrt$$once(vrt$$once_t *once, void (*fn)(void)) { pthread_once(once, fn); }

#define VRT$TLS __thread

#endif
