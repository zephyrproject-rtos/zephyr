/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_KERNEL_SMP_CPU_OWNED_TRANSPORT_H_
#define ZEPHYR_KERNEL_SMP_CPU_OWNED_TRANSPORT_H_

#include <stdbool.h>
#include <zephyr/sys/dlist.h>

/*
 * Hold the destination lock with local IRQs masked for all four operations.
 * Use a dedicated, initially unlinked node and keep its destination fixed
 * until take or cancel returns it to the caller. Source and destination
 * are distinct CPU IDs.
 */

/* Coalesce duplicate posts. Signal the destination only on an empty-to-busy transition. */
bool z_owned_post(unsigned int src, unsigned int dst, sys_dnode_t *node);

/* Return the next request in round-robin order across sources, or NULL. */
sys_dnode_t *z_owned_take(unsigned int dst);

/* Remove any pending reference before reusing or freeing the enclosing object. */
void z_owned_cancel(unsigned int dst, sys_dnode_t *node);

/* Check for remaining work before stopping a drain or going idle. */
bool z_owned_pending(unsigned int dst);

#endif /* ZEPHYR_KERNEL_SMP_CPU_OWNED_TRANSPORT_H_ */
