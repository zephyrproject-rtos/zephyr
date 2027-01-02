/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Follows the failure record over two resets. The same critical test crashes the CPU in the
 * first boot, fails in the second and passes in the third.
 */

#include <errno.h>

#include <zephyr/fatal.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/safety/self_test.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>

#define COUNTING 0xc0a57e12U

static __noinit struct {
	uint32_t state;
	uint32_t boot;
} counter;

static int fn_pass(const struct self_test_context *ctx)
{
	ARG_UNUSED(ctx);
	return 0;
}

static int fn_crash_fail_pass(const struct self_test_context *ctx)
{
	ARG_UNUSED(ctx);

	if (counter.state != COUNTING) {
		/* A debug probe resets the board before it flashes another program. Leave nothing
		 * in RAM then, and do not crash.
		 */
		k_busy_wait(USEC_PER_SEC);
		counter.state = COUNTING;
		counter.boot = 0;
	}

	counter.boot++;
	printk("boot %u\n", counter.boot);

	if (counter.boot == 1) {
		k_oops();
	}

	return (counter.boot == 2) ? -EIO : 0;
}

/* Runs before the subsystem reports the last boot. The report must survive that. */
SELF_TEST_DEFINE(early_pass, SELF_TEST_CAT_CPU, SELF_TEST_LEVEL_EARLY, 10,
		 SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_CRITICAL, fn_pass, "critical, passes");

SELF_TEST_DEFINE(unstable, SELF_TEST_CAT_RAM, SELF_TEST_LEVEL_POST_KERNEL, 10,
		 SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_CRITICAL, fn_crash_fail_pass,
		 "critical, crashes, then fails, then passes");

/* A test that crashes the CPU ends here and not in self_test_safe_state(). */
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(reason);
	ARG_UNUSED(esf);

	LOG_PANIC();
	sys_reboot(SYS_REBOOT_COLD);
}

int main(void)
{
	/* The next run on the same board starts over. */
	counter.state = 0;
	printk("all tests passed\n");

	return 0;
}
