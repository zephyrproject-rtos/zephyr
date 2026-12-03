/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * HVX context management
 *
 * Each context is a full set of HVX registers. SSR.XA selects one and
 * SSR.XE enables HVX, both set through HVM hwconfig. A thread that uses
 * HVX owns a context, so a switch only changes XA and XE.
 *
 * Threads start with XE off. Their first HVX instruction traps into
 * z_hexagon_hvx_trap(), which assigns a context. If none is free, the lowest
 * priority owner's registers are saved to its thread and restored on its
 * next use.
 *
 * The contexts are shared by all CPUs, and one is never taken while a CPU
 * has it enabled. If no context can be taken, the trap returns without
 * one and the packet traps again until one can.
 */

#include <errno.h>
#include <stddef.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>
#include <zephyr/arch/hexagon/hvx.h>
#include <kernel_arch_func.h>
#include <ksched.h>
#include <hexagon_vm.h>
#include <hexagon_hvx.h>

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

/* vmem ignores the low address bits, every vector must be VLEN aligned */
BUILD_ASSERT((offsetof(struct _hvx_context, v) % HEXAGON_HVX_VLEN) == 0U);
BUILD_ASSERT((offsetof(struct _hvx_context, q) % HEXAGON_HVX_VLEN) == 0U);
#ifdef HEXAGON_HVX_QFEXT
BUILD_ASSERT((offsetof(struct _hvx_context, qfext) % HEXAGON_HVX_VLEN) == 0U);
#endif

/* SSR.XA is 3 bits wide */
#define HVX_MAX_CONTEXTS 8U
#define HVX_NO_CONTEXT   HVX_MAX_CONTEXTS

#define HWCONFIG_EXTBITS  3U
#define HWCONFIG_EXTPOWER 5U

/*
 * Owner of each context. Like the pole star, a context stays put with its
 * thread until that thread lets go.
 */
static struct k_thread *hvx_owner[HVX_MAX_CONTEXTS];
static uint32_t hvx_num_contexts;
static uint32_t hvx_next_victim;

/*
 * Protects hvx_owner, hvx_next_victim and the per-thread HVX fields on SMP.
 * Callers already have interrupts locked, and a k_spinlock would lock them
 * again at the cost of an HVM trap.
 */
static atomic_t hvx_lock;

static void hvx_lock_take(void)
{
	if (!IS_ENABLED(CONFIG_SMP)) {
		return;
	}

	while (!atomic_cas(&hvx_lock, 0, 1)) {
		arch_spin_relax();
	}
}

static void hvx_lock_give(void)
{
	if (IS_ENABLED(CONFIG_SMP)) {
		(void)atomic_clear(&hvx_lock);
	}
}

/* Current XA/XE of each CPU */
struct hvx_hw_state {
	uint32_t xa;
	bool xe;
};

static struct hvx_hw_state hvx_hw[CONFIG_MP_MAX_NUM_CPUS];

static struct hvx_hw_state *hvx_hw_curr(void)
{
	return &hvx_hw[arch_proc_id()];
}

static void hvx_set(uint32_t xa, bool xe)
{
	struct hvx_hw_state *hw = hvx_hw_curr();

	if ((xe == hw->xe) && (!xe || (xa == hw->xa))) {
		return;
	}

	(void)hexagon_vm_hwconfig(HWCONFIG_EXTBITS, 0U, xa, xe ? 1U : 0U);
	hw->xa = xa;
	hw->xe = xe;
}

static void hvx_off(void)
{
	hvx_set(hvx_hw_curr()->xa, false);
}

static bool hvx_enabled_on_any_cpu(uint32_t ctx)
{
	unsigned int num_cpus = arch_num_cpus();

	for (unsigned int i = 0U; i < num_cpus; i++) {
		if (hvx_hw[i].xe && (hvx_hw[i].xa == ctx)) {
			return true;
		}
	}

	return false;
}

static bool hvx_owns(const struct k_thread *thread)
{
	int8_t ctx = thread->arch.hvx_ctx;

	return (ctx >= 0) && ((uint32_t)ctx < hvx_num_contexts) && (hvx_owner[ctx] == thread);
}

/*
 * Runs at POST_KERNEL because a hwconfig call outside the VM's trap mask
 * comes back as a trap0 event, and that exit path needs the scheduler.
 */
static int hvx_init(void)
{
	uint32_t contexts = hexagon_vm_getinfo(vm_info_hvx_contexts);
	int32_t ret;

	/*
	 * If HVM switches HVX contexts on its own (hvx_switch != 0) it ignores
	 * our XA/XE, and per-thread contexts are off the table.
	 */
	if ((contexts == 0U) || (hexagon_vm_getinfo(vm_info_hvx_vlength) != HEXAGON_HVX_VLEN) ||
	    (hexagon_vm_getinfo(vm_info_hvx_switch) != 0U)) {
		return 0;
	}

	ret = hexagon_vm_hwconfig(HWCONFIG_EXTPOWER, 0U, 1U, 0U);
	if (ret == 0) {
		ret = hexagon_vm_hwconfig(HWCONFIG_EXTBITS, 0U, 0U, 0U);
	}
	if (ret != 0) {
		LOG_WRN("HVX: hwconfig not allowed for this VM");
		return 0;
	}
	hvx_num_contexts = MIN(contexts, HVX_MAX_CONTEXTS);

	if (IS_ENABLED(CONFIG_SMP) && (hvx_num_contexts < arch_num_cpus())) {
		LOG_WRN("HVX: %u contexts for %u CPUs, HVX threads may wait",
			hvx_num_contexts, arch_num_cpus());
	}

	return 0;
}

SYS_INIT(hvx_init, POST_KERNEL, 0);

void z_hexagon_hvx_switch(void)
{
	if (!hvx_owns(_current)) {
		hvx_off();
		return;
	}

	hvx_lock_take();

	if (hvx_owns(_current)) {
		hvx_set((uint32_t)_current->arch.hvx_ctx, true);
	} else {
		hvx_off();
	}

	hvx_lock_give();
}

/*
 * HVM leaves XE as the interrupted thread had it. Without this an ISR
 * would run HVX code on that thread's context instead of trapping.
 */
void z_hexagon_hvx_isr_enter(void)
{
	hvx_off();
}

/* Whether the owner of ctx may lose it to requester. */
static bool hvx_evictable(uint32_t ctx, const struct k_thread *requester, bool preemptible)
{
	const struct k_thread *owner = hvx_owner[ctx];

	if (hvx_enabled_on_any_cpu(ctx)) {
		return false;
	}

	return !preemptible || !z_is_thread_ready(owner) ||
	       !z_is_prio1_higher_than_prio2(owner->base.prio, requester->base.prio);
}

/* Lowest priority evictable owner, round-robin among equals */
static uint32_t hvx_pick_victim(const struct k_thread *requester, bool preemptible)
{
	uint32_t victim_ctx = HVX_NO_CONTEXT;

	for (uint32_t i = 0U; i < hvx_num_contexts; i++) {
		uint32_t ctx = (hvx_next_victim + i) % hvx_num_contexts;

		if (!hvx_evictable(ctx, requester, preemptible)) {
			continue;
		}
		if ((victim_ctx == HVX_NO_CONTEXT) ||
		    z_is_prio1_higher_than_prio2(hvx_owner[victim_ctx]->base.prio,
						 hvx_owner[ctx]->base.prio)) {
			victim_ctx = ctx;
		}
	}

	if (victim_ctx != HVX_NO_CONTEXT) {
		hvx_next_victim = (victim_ctx + 1U) % hvx_num_contexts;
	}

	return victim_ctx;
}

static void hvx_evict(uint32_t ctx)
{
	struct k_thread *owner = hvx_owner[ctx];

	hvx_set(ctx, true);
	z_hexagon_hvx_save(&owner->arch.saved_hvx_context);
	owner->arch.hvx_saved = true;
	owner->arch.hvx_ctx = -1;
	hvx_owner[ctx] = NULL;
}

static uint32_t hvx_take_context(const struct k_thread *requester, bool preemptible)
{
	uint32_t ctx;

	for (ctx = 0U; ctx < hvx_num_contexts; ctx++) {
		if (hvx_owner[ctx] == NULL) {
			return ctx;
		}
	}

	ctx = hvx_pick_victim(requester, preemptible);
	if (ctx != HVX_NO_CONTEXT) {
		hvx_evict(ctx);
	}

	return ctx;
}

/* Give thread a context, or return false if none can be taken now */
static bool hvx_claim(struct k_thread *thread, bool preemptible)
{
	uint32_t ctx = hvx_take_context(thread, preemptible);

	if (ctx == HVX_NO_CONTEXT) {
		return false;
	}

	hvx_owner[ctx] = thread;
	thread->arch.hvx_ctx = (int8_t)ctx;
	hvx_set(ctx, true);

	if (thread->arch.hvx_saved) {
		z_hexagon_hvx_restore(&thread->arch.saved_hvx_context);
		thread->arch.hvx_saved = false;
	} else {
		z_hexagon_hvx_zero();
	}

	return true;
}

bool z_hexagon_hvx_trap(bool irqs_enabled)
{
	struct k_thread *thread = _current;
	bool preemptible = irqs_enabled && (thread_is_preemptible(thread) != 0);
	struct hvx_hw_state *hw;
	bool wait = false;
	bool ok;

	if (hvx_num_contexts == 0U) {
		LOG_ERR("HVX: not available");
		return false;
	}

	if (arch_is_in_isr()) {
		LOG_ERR("HVX: used in ISR");
		return false;
	}

	hvx_lock_take();
	hw = hvx_hw_curr();

	if (hw->xe) {
		/* XE already on, so not a first-use trap */
		LOG_ERR("HVX: coprocessor error, XA=%u", hw->xa);
		ok = false;
	} else if (hvx_owns(thread)) {
		hvx_set((uint32_t)thread->arch.hvx_ctx, true);
		ok = true;
	} else {
		ok = true;
		wait = !hvx_claim(thread, preemptible);
	}

	hvx_lock_give();

	if (wait) {
		/* The packet traps again, with interrupts taken in between */
		arch_spin_relax();
	}

	return ok;
}

void z_hexagon_hvx_thread_release(struct k_thread *thread)
{
	hvx_lock_take();

	if (hvx_owns(thread)) {
		hvx_owner[thread->arch.hvx_ctx] = NULL;
	}
	thread->arch.hvx_ctx = -1;
	thread->arch.hvx_saved = false;

	if (thread == _current) {
		hvx_off();
	}

	hvx_lock_give();
}

uint32_t hexagon_hvx_contexts(void)
{
	return hvx_num_contexts;
}

int hexagon_hvx_release(void)
{
	unsigned int key;

	if (arch_is_in_isr()) {
		return -EPERM;
	}

	key = arch_irq_lock();
	z_hexagon_hvx_thread_release(_current);
	arch_irq_unlock(key);

	return 0;
}
