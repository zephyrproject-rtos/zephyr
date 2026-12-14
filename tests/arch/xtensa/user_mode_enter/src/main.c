/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <xtensa/config/core-isa.h>

#define NUM_QUADS (XCHAL_NUM_AREGS / 4U)

/*
 * z_thread_entry() runs one quad above the frame of
 * xtensa_userspace_enter() and calls the user entry point first, with
 * CALLX8, which puts the frame of probe_quads() three quads above it,
 * with the third argument in A4.  Quads 5 to NUM_QUADS - 1 above it have
 * not been written by user code yet: they start at A8 of the first frame
 * of probe_quads().
 *
 * This holds as long as z_thread_entry() makes no call before the entry
 * point.  An interrupt taken before probe_quads() has read the registers
 * leaves values of the kernel in them, as the interrupt exit path only
 * restores the live frames, so a dirty probe is retried: one without any
 * value of the kernel is enough, while a register file that is not cleared
 * fails every attempt.
 */
#define FIRST_REG 4U
#define NUM_REGS  ((NUM_QUADS - 5U) * 4U)
#define DEPTH     ((FIRST_REG + NUM_REGS + 11U) / 12U)
#define ATTEMPTS  3U

void probe_quads(void *buf, void *depth, void *unused);

static ZTEST_BMEM uint32_t regs[DEPTH * 12U];

static void kernel_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_thread_user_mode_enter(probe_quads, regs, (void *)DEPTH, NULL);
}

/*
 * Drop to user mode and read the registers user code has not written
 * yet: they must all be zero, so no value of the kernel is left in the
 * register file.
 */
ZTEST(xtensa_user_mode_enter, test_register_file_cleared)
{
	static K_THREAD_STACK_DEFINE(stack, 2048);
	static struct k_thread thread;
	size_t dirty = 0U;

	for (uint32_t attempt = 0U; attempt < ATTEMPTS; attempt++) {
		(void)memset(regs, 0xff, sizeof(regs));

		k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), kernel_entry, NULL,
				NULL, NULL, K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
		zassert_ok(k_thread_join(&thread, K_FOREVER));

		for (dirty = FIRST_REG; dirty < (FIRST_REG + NUM_REGS); dirty++) {
			if (regs[dirty] != 0U) {
				break;
			}
		}

		if (dirty == (FIRST_REG + NUM_REGS)) {
			break;
		}
	}

	zassert_equal(dirty, FIRST_REG + NUM_REGS, "A%zu of frame %zu is 0x%08x",
		      (dirty % 12U) + 4U, dirty / 12U, regs[dirty]);
}

ZTEST_SUITE(xtensa_user_mode_enter, NULL, NULL, NULL, NULL, NULL);
