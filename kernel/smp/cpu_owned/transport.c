/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

#include "transport.h"

#define RING_SIZE 4U
#define SOURCES   (CONFIG_MP_MAX_NUM_CPUS - 1U)

BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS >= 2 && CONFIG_MP_MAX_NUM_CPUS <= 8);

struct owned_fifo {
	sys_dnode_t *ring[RING_SIZE];
	sys_dlist_t overflow;
	uint8_t head;
	uint8_t count;
};

struct z_owned_inbox {
	struct owned_fifo fifo[SOURCES];
	uint8_t active;
	uint8_t next;
};

static struct z_owned_inbox inboxes[CONFIG_MP_MAX_NUM_CPUS];

bool z_owned_pending(unsigned int dst)
{
	return inboxes[dst].active != 0U;
}

bool z_owned_post(unsigned int src, unsigned int dst, sys_dnode_t *node)
{
	struct z_owned_inbox *inbox = &inboxes[dst];
	bool notify = !z_owned_pending(dst);

	__ASSERT_NO_MSG(src != dst && src < CONFIG_MP_MAX_NUM_CPUS);
	if (sys_dnode_is_linked(node)) {
		return false;
	}

	/* Omit the destination's own source slot. */
	struct owned_fifo *fifo = &inbox->fifo[src < dst ? src : src - 1U];

	if (fifo->count == 0U) {
		sys_dlist_init(&fifo->overflow);
		inbox->active++;
	}

	if (fifo->count == RING_SIZE) {
		sys_dlist_append(&fifo->overflow, node);
	} else {
		/* Self-link ring entries so both tiers share one membership test. */
		sys_dlist_init(node);
		fifo->ring[(fifo->head + fifo->count) % RING_SIZE] = node;
		fifo->count++;
	}

	return notify;
}

static sys_dnode_t *pop_head(struct z_owned_inbox *inbox, struct owned_fifo *fifo)
{
	sys_dnode_t *node = fifo->ring[fifo->head];
	sys_dnode_t *refill = sys_dlist_get(&fifo->overflow);

	/* Overflow implies a full ring: the vacated head becomes the new tail. */
	fifo->ring[fifo->head] = refill;
	fifo->head = (fifo->head + 1U) % RING_SIZE;
	if (refill != NULL) {
		sys_dlist_init(refill);
	} else {
		fifo->count--;
		if (fifo->count == 0U) {
			inbox->active--;
		}
	}

	sys_dnode_init(node);
	return node;
}

sys_dnode_t *z_owned_take(unsigned int dst)
{
	struct z_owned_inbox *inbox = &inboxes[dst];

	for (size_t i = 0U; i < SOURCES; i++) {
		struct owned_fifo *fifo = &inbox->fifo[inbox->next];

		inbox->next = (inbox->next + 1U) % SOURCES;
		if (fifo->count != 0U) {
			return pop_head(inbox, fifo);
		}
	}

	return NULL;
}

void z_owned_cancel(unsigned int dst, sys_dnode_t *node)
{
	struct z_owned_inbox *inbox = &inboxes[dst];

	if (!sys_dnode_is_linked(node)) {
		return;
	}
	if (node->next != node) {
		sys_dlist_remove(node);
		return;
	}

	for (size_t i = 0U; i < SOURCES; i++) {
		struct owned_fifo *fifo = &inbox->fifo[i];

		for (size_t j = 0U; j < fifo->count; j++) {
			size_t pos = (fifo->head + j) % RING_SIZE;

			if (fifo->ring[pos] != node) {
				continue;
			}

			/* Move the canceled entry to the head without reordering survivors. */
			while (pos != fifo->head) {
				size_t prev = (pos + RING_SIZE - 1U) % RING_SIZE;

				fifo->ring[pos] = fifo->ring[prev];
				pos = prev;
			}
			fifo->ring[pos] = node;
			(void)pop_head(inbox, fifo);
			return;
		}
	}
}
