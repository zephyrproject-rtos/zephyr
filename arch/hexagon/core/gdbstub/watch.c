/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Watchpoints, emulated by removing R or W from the watched pages */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/debug/gdbstub.h>
#include <kernel_internal.h>
#include <hexagon_kernel_table.h>
#include "gdbstub_internal.h"
#ifdef CONFIG_HEXAGON_HVX
#include <hexagon_hvx.h>
#endif

#define WATCH_PAGE CONFIG_MMU_PAGE_SIZE
/* A watchpoint is at most a page, so spans at most two */
#define MAX_WATCH_PAGES (2U * HEXAGON_GDB_MAX_WATCHPOINTS)

/* The largest access, whose start BADVA is aligned to its size */
#ifdef CONFIG_HEXAGON_HVX
#define MAX_ACCESS HEXAGON_HVX_VLEN
#else
#define MAX_ACCESS sizeof(uint64_t)
#endif

struct watch_page {
	uint32_t va;
	/* PTE bits cleared while armed */
	uint32_t clear;
	/* Of those, the ones to set again */
	uint32_t restore;
	/* Protected, false while the page holds a thread */
	bool live;
};

static struct {
	struct hexagon_gdb_wp wps[HEXAGON_GDB_MAX_WATCHPOINTS];
	struct watch_page pages[MAX_WATCH_PAGES];
	size_t npages;
	bool armed;
} watch;

static bool overlaps(uint32_t page, uintptr_t start, size_t size)
{
	return (page < (start + size)) && (start < (page + WATCH_PAGE));
}

/* Event entry and exit use the thread structs and stacks. */
static bool page_has_thread(uint32_t page)
{
	for (struct k_thread *t = _kernel.threads; t != NULL; t = t->next_thread) {
		if (overlaps(page, t->stack_info.start, t->stack_info.size) ||
		    overlaps(page, (uintptr_t)t, sizeof(*t))) {
			return true;
		}
	}

	return false;
}

static void watch_build(void)
{
	watch.npages = 0U;

	for (size_t i = 0; i < ARRAY_SIZE(watch.wps); i++) {
		const struct hexagon_gdb_wp *wp = &watch.wps[i];
		/* Write watchpoints leave the page readable */
		uint32_t clear = (wp->type == HEXAGON_GDB_WP_WRITE) ? __HVM_PTE_W
								    : (__HVM_PTE_R | __HVM_PTE_W);

		for (uint32_t va = ROUND_DOWN(wp->addr, WATCH_PAGE); va < (wp->addr + wp->len);
		     va += WATCH_PAGE) {
			size_t n = 0U;

			while ((n < watch.npages) && (watch.pages[n].va != va)) {
				n++;
			}

			if (n == watch.npages) {
				watch.pages[n].va = va;
				watch.pages[n].clear = 0U;
				watch.npages++;
			}
			watch.pages[n].clear |= clear;
		}
	}
}

void hexagon_gdb_watch_arm(bool armed)
{
	if (armed == watch.armed) {
		return;
	}

	for (size_t i = 0; i < watch.npages; i++) {
		struct watch_page *w = &watch.pages[i];
		uint32_t *pte = hexagon_kernel_ptep(w->va);

		/* A thread created on the page since it was watched */
		if (armed) {
			w->live = !page_has_thread(w->va);
		}
		if (!w->live) {
			continue;
		}

		if (armed) {
			w->restore = *pte & w->clear;
			*pte &= ~w->clear;
		} else if (*pte != 0U) {
			/* Unless unmapped meanwhile */
			*pte |= w->restore;
		} else {
			/* Nothing to restore */
		}
		hexagon_kernel_ptes_changed(w->va, WATCH_PAGE, true);
	}

	watch.armed = armed && (watch.npages != 0U);
}

/* Pages used on events before the watched pages are restored cannot be watched. */
static bool watch_page_ok(uint32_t page)
{
	uintptr_t image = ROUND_UP(MAX((uintptr_t)__text_region_end,
				       (uintptr_t)__rodata_region_end), WATCH_PAGE);
	uint32_t rw = __HVM_PTE_R | __HVM_PTE_W;

	if ((page < image) || !hexagon_in_kernel_vm(page) ||
	    ((*hexagon_kernel_ptep(page) & rw) != rw) ||
	    hexagon_gdb_state_overlaps(page, WATCH_PAGE) ||
	    overlaps(page, (uintptr_t)&watch, sizeof(watch)) ||
	    overlaps(page, (uintptr_t)&_kernel, sizeof(_kernel)) ||
	    overlaps(page, (uintptr_t)hexagon_kernel_l1, sizeof(hexagon_kernel_l1)) ||
	    overlaps(page, (uintptr_t)&hexagon_kernel_vm_l2, sizeof(hexagon_kernel_vm_l2))) {
		return false;
	}

	for (size_t i = 0; i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		if (overlaps(page, (uintptr_t)K_KERNEL_STACK_BUFFER(z_interrupt_stacks[i]),
			     K_KERNEL_STACK_SIZEOF(z_interrupt_stacks[i]))) {
			return false;
		}
	}

	return !page_has_thread(page);
}

static struct hexagon_gdb_wp *watch_find(uint8_t type, uint32_t addr, uint32_t len)
{
	for (size_t i = 0; i < ARRAY_SIZE(watch.wps); i++) {
		struct hexagon_gdb_wp *wp = &watch.wps[i];

		if ((wp->len == len) && (wp->addr == addr) && (wp->type == type)) {
			return wp;
		}
	}

	return NULL;
}

int hexagon_gdb_watch_add(uint8_t type, uint32_t addr, uint32_t len)
{
	struct hexagon_gdb_wp *slot;
	uint8_t align;

	if ((len == 0U) || (len > WATCH_PAGE) || !gdb_mem_can_write(addr, len, &align) ||
	    !watch_page_ok(ROUND_DOWN(addr, WATCH_PAGE)) ||
	    !watch_page_ok(ROUND_DOWN(addr + len - 1U, WATCH_PAGE))) {
		return HEXAGON_GDB_BP_ERROR;
	}

	if (watch_find(type, addr, len) != NULL) {
		return HEXAGON_GDB_BP_OK;
	}

	slot = watch_find(0U, 0U, 0U);
	if (slot == NULL) {
		return HEXAGON_GDB_BP_ERROR;
	}

	*slot = (struct hexagon_gdb_wp){.addr = addr, .len = len, .type = type};
	watch_build();

	return HEXAGON_GDB_BP_OK;
}

int hexagon_gdb_watch_remove(uint8_t type, uint32_t addr, uint32_t len)
{
	struct hexagon_gdb_wp *wp = watch_find(type, addr, len);

	if ((len == 0U) || (wp == NULL)) {
		return HEXAGON_GDB_BP_ERROR;
	}

	*wp = (struct hexagon_gdb_wp){0};
	watch_build();

	return HEXAGON_GDB_BP_OK;
}

void hexagon_gdb_watch_forget(void)
{
	memset(watch.wps, 0, sizeof(watch.wps));
	watch_build();
}

/* The watchpoint a protection fault at badva hits, if any */
static const struct hexagon_gdb_wp *watch_hit(uint32_t cause, uint32_t badva)
{
	for (size_t i = 0; i < ARRAY_SIZE(watch.wps); i++) {
		const struct hexagon_gdb_wp *wp = &watch.wps[i];
		bool type_ok = (wp->type == HEXAGON_GDB_WP_ACCESS) ||
			       ((wp->type == HEXAGON_GDB_WP_WRITE) &&
				(cause == HEXAGON_CAUSE_NO_WRITE)) ||
			       ((wp->type == HEXAGON_GDB_WP_READ) &&
				(cause == HEXAGON_CAUSE_PAGE_FAULT));
		/* The access may reach the end of its MAX_ACCESS block. */
		bool in = (badva < (wp->addr + wp->len)) &&
			  (wp->addr < (ROUND_DOWN(badva, MAX_ACCESS) + MAX_ACCESS));

		if ((wp->len != 0U) && type_ok && in) {
			return wp;
		}
	}

	return NULL;
}

bool hexagon_gdb_watch_fault(uint32_t cause, uint32_t badva, struct hexagon_gdb_wp *hit)
{
	const struct hexagon_gdb_wp *wp;
	size_t i = 0;

	/* A read of a page without R has no translation */
	if (!watch.armed ||
	    ((cause != HEXAGON_CAUSE_PAGE_FAULT) && (cause != HEXAGON_CAUSE_NO_WRITE))) {
		return false;
	}

	while ((i < watch.npages) && (watch.pages[i].va != ROUND_DOWN(badva, WATCH_PAGE))) {
		i++;
	}

	if ((i == watch.npages) || !watch.pages[i].live) {
		return false;
	}

	wp = watch_hit(cause, badva);
	*hit = (wp != NULL) ? *wp : (struct hexagon_gdb_wp){0};

	return true;
}
