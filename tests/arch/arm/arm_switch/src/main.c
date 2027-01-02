/*
 * Copyright 2025 The ChromiumOS Authors
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/ztest.h>
#include <kernel_arch_func.h>

#ifdef CONFIG_MULTITHREADING
#error "Test does not work with CONFIG_MULTITHREADING=y"
#endif

static char stack[4096];

/* Stand-ins for the main and my_fn() threads.  Like the kernel, the
 * test sets _current to the incoming thread before arm_m_switch(), and
 * in z_get_next_switch_handle() for PendSV.  The switch code keeps
 * each thread's EXC_RETURN in its thread struct.
 */
static struct k_thread main_th, my_th;
static struct k_thread *pendsv_next;

static bool my_fn_ran;

/* Any interrupt exit pends PendSV too, as ready_q.cache isn't _current:
 * only switch when switch_to() asked for it.
 */
void *z_get_next_switch_handle(void *interrupted)
{
	struct k_thread *next = (pendsv_next != NULL) ? pendsv_next : _current;

	pendsv_next = NULL;
	_current->switch_handle = interrupted;
	_current_cpu->current = next;
	return next->switch_handle;
}

void z_arm_pendsv(void);

static void switch_to(struct k_thread *next, bool use_pendsv)
{
	if (use_pendsv) {
		pendsv_next = next;
		SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
		__DSB();
		__ISB();
	} else {
		struct k_thread *prev = _current;
		/* Like the kernel: arch_switch() is called and returns with
		 * interrupts locked
		 */
		unsigned int key = arch_irq_lock();

		_current_cpu->current = next;
		arm_m_switch(next->switch_handle, &prev->switch_handle);
		arch_irq_unlock(key);
	}
}

static void my_fn(void *a, void *b, void *c, void *d)
{
	zassert_equal((int)a, 0);
	zassert_equal((int)b, 1);
	zassert_equal((int)c, 2);

	register int A = 11;
	register int B = 12;
	register int C = 13;
	register int D = 14;
	register int E = 15;

#ifdef CONFIG_CPU_HAS_FPU
	register float FA = 11.0f;
	register float FB = 12.0f;
	register float FC = 13.0f;
#endif

	for (int n = 0; /**/; n++) {
		printk("%s:%d iter %d\n", __func__, __LINE__, n);

		my_fn_ran = true;

		/* Alternate between the two switch paths */
		switch_to(&main_th, (n & 1) != 0);

		zassert_equal(A, 11);
		zassert_equal(B, 12);
		zassert_equal(C, 13);
		zassert_equal(D, 14);
		zassert_equal(E, 15);
#ifdef CONFIG_CPU_HAS_FPU
		zassert_equal(FA, 11.0f);
		zassert_equal(FB, 12.0f);
		zassert_equal(FC, 13.0f);
#endif
	}
}

ZTEST(arm_m_switch, test_smoke)
{
	/* "register" variables don't strictly force the compiler not
	 * to spill them, but inspecting the generated code shows it's
	 * leaving them in place across the switch.
	 */
	register int A = 1;
	register int B = 2;
	register int C = 3;
	register int D = 4;
	register int E = 5;

#ifdef CONFIG_CPU_HAS_FPU
	/* Prime all the FPU registers with something I can recognize in a debugger */
	uint32_t sregs[32];

	for (int i = 0; i < 32; i++) {
		sregs[i] = 0x3f800000 + i;
	}
	__asm__ volatile("vldm %0, {s0-s31}" ::"r"(sregs));

	register float FA = 1.0f;
	register float FB = 2.0f;
	register float FC = 3.0f;
#endif

	_current_cpu->current = &main_th;
	my_th.switch_handle = arm_m_new_stack(stack, sizeof(stack), my_fn, (void *)0, (void *)1,
					      (void *)2, NULL);
#ifdef CONFIG_ARM_STORE_EXC_RETURN
	/* Low byte of EXC_RETURN 0xfffffffd: thread mode, PSP, basic frame */
	my_th.arch.mode_exc_return = 0xfd;
#endif

	int cycles = 16;

	/* Switch to and from a foreign stack through both the SVC of
	 * arm_m_switch() and PendSV, in all four combinations.
	 */
	for (int n = 0; n < cycles; n++) {
		printk("main() switching to my_fn() (iter %d)...\n", n);
		my_fn_ran = false;
		switch_to(&my_th, (n & 2) != 0);
		printk("...and back\n");

		zassert_true(my_fn_ran);
		zassert_equal(A, 1);
		zassert_equal(B, 2);
		zassert_equal(C, 3);
		zassert_equal(D, 4);
		zassert_equal(E, 5);
#ifdef CONFIG_CPU_HAS_FPU
		zassert_equal(FA, 1.0f);
		zassert_equal(FB, 2.0f);
		zassert_equal(FC, 3.0f);
#endif
	}
}

/* Makes a copy of the vector table in writable RAM (it's generally in
 * a ROM section), redirects VTOR to it, and installs z_arm_pendsv(),
 * which the build leaves out without CONFIG_MULTITHREADING.
 */
static void *vector_hijack(void)
{
	static uint32_t __aligned(1024) vectors[256];
	const uint32_t *vtor = (const uint32_t *)_vector_start;

	/* Vector count: _vector_start/end set by the linker. */
	int nv = (&_vector_end[0] - &_vector_start[0]) / sizeof(uint32_t);

	for (int i = 0; i < nv; i++) {
		vectors[i] = vtor[i];
	}
	vectors[14] = (uint32_t)z_arm_pendsv;
	/* Vector fetches read memory, not the data cache */
	sys_cache_data_flush_range(vectors, sizeof(vectors));
	SCB->VTOR = (uint32_t)&vectors[0];
	__DSB();
	__ISB();

	return NULL;
}

ZTEST_SUITE(arm_m_switch, NULL, vector_hijack, NULL, NULL, NULL);
