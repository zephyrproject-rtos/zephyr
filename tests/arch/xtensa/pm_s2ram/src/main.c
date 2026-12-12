/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/common/pm_s2ram.h>
#include <zephyr/arch/xtensa/cp_sharing.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/irq_offload.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/ztest.h>

#include <xtensa/config/core-isa.h>
#include <xtensa_s2ram.h>

/*
 * Tests arch_pm_s2ram_suspend() on Xtensa without power-off hardware.
 *
 * The early exit tests pass a system_off() that returns, as a SoC does when
 * the power-off is refused, and check that suspend returns -EBUSY with the
 * caller's frames, PS and interrupts intact.
 *
 * The resume tests pass power_off(), which calls test_power_off()
 * (power_off.S): it puts the core registers in their reset state or fills
 * them with junk and jumps to the reset vector, with RAM kept, like a power
 * cycle. The reset vector finds the marker and restores the saved context,
 * and suspend returns 0 as if system_off() had powered the core off.
 */

/* INTLEVEL, EXCM, UM, RING and WOE */
#define PS_CHECK_MASK 0x400ffU

extern struct xtensa_s2ram_save_area xtensa_s2ram_area;
FUNC_NORETURN void test_power_off(void);

static volatile uint32_t off_calls;
static volatile bool marked_in_off;
static volatile int pm_entry_ret;
static volatile uint32_t pm_exit_calls;

static inline uint32_t ps_get(void)
{
	uint32_t ps;

	__asm__ volatile("rsr.ps %0" : "=a"(ps));
	return ps;
}

/* Count system_off() calls and record whether the marker was set by then */
static void record_off_call(void)
{
	off_calls = off_calls + 1U;
	marked_in_off = xtensa_s2ram_area.magic == XTENSA_S2RAM_MAGIC;
}

static int refuse_off(void)
{
	record_off_call();
	return -EIO;
}

static __noinline uint32_t pressure_0(void)
{
	return 0U;
}

/* pressure_<n>() returns 0+1+...+n through n nested calls */
#define PRESSURE_DEFINE(n, _)                                                                      \
	static __noinline uint32_t UTIL_CAT(pressure_, UTIL_INC(n))(void)                          \
	{                                                                                          \
		volatile uint32_t local = (n) + 1U;                                                \
                                                                                                   \
		return UTIL_CAT(pressure_, n)() + local;                                           \
	}

LISTIFY(16, PRESSURE_DEFINE, ())

/* Refuse the power-off after spilling the windows of every caller to the stack */
static int refuse_off_after_window_overflow(void)
{
	record_off_call();
	return (pressure_16() == 136U) ? -EBUSY : -EIO;
}

static int power_off(void)
{
	record_off_call();
	test_power_off();
}

#define MAX_DEPTH 12

static uint32_t frame_check(uint32_t depth, uint32_t seed, uint32_t a, uint32_t b)
{
	zassert_equal(a, (seed * 3U) + 1U, "frame %u corrupted", depth);
	zassert_equal(b, seed ^ 0xa5a5a5a5U, "frame %u corrupted", depth);

	return a + b;
}

static __noinline uint32_t frame_0(uint32_t seed, pm_s2ram_system_off_fn_t off, int *ret)
{
	volatile uint32_t a = (seed * 3U) + 1U;
	volatile uint32_t b = seed ^ 0xa5a5a5a5U;

	*ret = arch_pm_s2ram_suspend(off);

	return frame_check(0U, seed, a, b);
}

/* frame_<n>() calls frame_<n-1>() with seed + 1 and checks its own locals afterwards */
#define FRAME_DEFINE(n, _)                                                                         \
	static __noinline uint32_t UTIL_CAT(frame_, UTIL_INC(n))(                                  \
		uint32_t seed, pm_s2ram_system_off_fn_t off, int *ret)                             \
	{                                                                                          \
		volatile uint32_t a = (seed * 3U) + 1U;                                            \
		volatile uint32_t b = seed ^ 0xa5a5a5a5U;                                          \
		uint32_t sum = UTIL_CAT(frame_, n)(seed + 1U, off, ret);                           \
                                                                                                   \
		return sum + frame_check((n) + 1U, seed, a, b);                                    \
	}

LISTIFY(MAX_DEPTH, FRAME_DEFINE, ())

#define FRAME_REF(n, _) UTIL_CAT(frame_, UTIL_INC(n))

typedef uint32_t (*frame_fn_t)(uint32_t seed, pm_s2ram_system_off_fn_t off, int *ret);

/*
 * Suspend from depth nested calls, each holding locals derived from seed, and
 * check that every frame still has its values after suspend returns. Returns
 * the sum of the locals, which expected_sum() computes independently.
 */
static uint32_t suspend_at_depth(uint32_t depth, uint32_t seed, pm_s2ram_system_off_fn_t off,
				 int *ret)
{
	static const frame_fn_t frames[] = {frame_0, LISTIFY(MAX_DEPTH, FRAME_REF, (,))};

	zassert_true(depth < ARRAY_SIZE(frames));

	return frames[depth](seed, off, ret);
}

static uint32_t expected_sum(uint32_t depth, uint32_t seed)
{
	uint32_t sum = 0U;

	for (uint32_t i = 0U; i <= depth; i++) {
		sum += ((seed + i) * 3U) + 1U + ((seed + i) ^ 0xa5a5a5a5U);
	}

	return sum;
}

static int suspend_irq_locked(pm_s2ram_system_off_fn_t off)
{
	unsigned int key = arch_irq_lock();
	int ret = arch_pm_s2ram_suspend(off);

	arch_irq_unlock(key);
	return ret;
}

static volatile uint32_t offload_calls;

static void offload_fn(const void *arg)
{
	ARG_UNUSED(arg);
	offload_calls = offload_calls + 1U;
}

/* A software interrupt and the system timer still work after suspend */
static void check_interrupts(void)
{
	int64_t start = k_uptime_get();

	offload_calls = 0U;
	irq_offload(offload_fn, NULL);
	zassert_equal(offload_calls, 1U, "software interrupt not taken");

	k_msleep(20);
	zassert_true(k_uptime_get() - start >= 20, "timer interrupt not taken");
}

/* A refused power-off returns -EBUSY with the marker cleared and PS unchanged */
ZTEST(xtensa_pm_s2ram, test_early_exit)
{
	uint32_t ps = ps_get();

	zassert_equal(suspend_irq_locked(refuse_off), -EBUSY);
	zassert_equal(off_calls, 1U);
	zassert_true(marked_in_off, "marker not set when system_off() runs");
	zassert_false(pm_s2ram_mark_check_and_clear(), "marker left set");
	zassert_equal(ps_get() & PS_CHECK_MASK, ps & PS_CHECK_MASK);
	check_interrupts();
}

/* A refused power-off keeps the frames of 0 to 12 nested callers */
ZTEST(xtensa_pm_s2ram, test_early_exit_keeps_caller_frames)
{
	int ret;

	for (uint32_t depth = 0U; depth <= MAX_DEPTH; depth++) {
		zassert_equal(suspend_at_depth(depth, 100U + depth, refuse_off, &ret),
			      expected_sum(depth, 100U + depth), "depth %u", depth);
		zassert_equal(ret, -EBUSY);
	}
}

/*
 * A window overflow in system_off() before it returns can overwrite the base
 * save area of suspend's caller; the early exit restores it.
 */
ZTEST(xtensa_pm_s2ram, test_early_exit_after_window_overflow)
{
	int ret;

	zassert_equal(suspend_at_depth(MAX_DEPTH, 7U, refuse_off_after_window_overflow, &ret),
		      expected_sum(MAX_DEPTH, 7U));
	zassert_equal(ret, -EBUSY);
	zassert_equal(off_calls, 1U);
}

/*
 * Resume from the reset vector returns 0 in the same thread, with the marker
 * cleared, PS restored and interrupts working.
 */
ZTEST(xtensa_pm_s2ram, test_resume)
{
	uint32_t ps = ps_get();
	k_tid_t self = k_current_get();

	zassert_equal(suspend_irq_locked(power_off), 0);
	zassert_equal(off_calls, 1U);
	zassert_true(marked_in_off, "marker not set when system_off() runs");
	zassert_false(pm_s2ram_mark_check_and_clear(), "marker left set");
	zassert_equal(ps_get() & PS_CHECK_MASK, ps & PS_CHECK_MASK);
	zassert_equal(k_current_get(), self);
	check_interrupts();
}

/* Resume keeps the frames of 12 nested callers */
ZTEST(xtensa_pm_s2ram, test_resume_keeps_caller_frames)
{
	unsigned int key = arch_irq_lock();
	uint32_t sum;
	int ret;

	sum = suspend_at_depth(MAX_DEPTH, 0x13579bdfU, power_off, &ret);
	arch_irq_unlock(key);

	zassert_equal(ret, 0);
	zassert_equal(sum, expected_sum(MAX_DEPTH, 0x13579bdfU));
}

/* Ten suspend and resume cycles in a row */
ZTEST(xtensa_pm_s2ram, test_repeated_resume)
{
	for (int i = 0; i < 10; i++) {
		zassert_equal(suspend_irq_locked(power_off), 0, "iteration %d", i);
	}
	zassert_equal(off_calls, 10U);
	check_interrupts();
}

#if XCHAL_HAVE_CP
/* A refused power-off leaves CPENABLE as it was */
ZTEST(xtensa_pm_s2ram, test_early_exit_keeps_cpenable)
{
	uint32_t cpenable = 0U;
	uint32_t saved, after;

#ifdef CONFIG_XTENSA_EAGER_CP_SHARING
	/* Eager sharing saves the shared coprocessor on every interrupt */
	cpenable = BIT(XTENSA_CP_ID);
#endif
	__asm__ volatile("rsr.cpenable %0" : "=a"(saved));
	__asm__ volatile("wsr.cpenable %0; rsync" : : "a"(cpenable));

	zassert_equal(suspend_irq_locked(refuse_off), -EBUSY);

	__asm__ volatile("rsr.cpenable %0" : "=a"(after));
	__asm__ volatile("wsr.cpenable %0; rsync" : : "a"(saved));
	zassert_equal(after, cpenable, "CPENABLE 0x%x after a refused power-off", after);
}
#endif

#ifdef CONFIG_THREAD_LOCAL_STORAGE
static __thread uint32_t tls_value;

static __noinline k_tid_t current_get(void)
{
	return k_current_get();
}

static __noinline uint32_t *tls_value_get(void)
{
	return &tls_value;
}

/* Called through a pointer so that nothing read before suspend is reused */
static k_tid_t (*volatile current_getter)(void) = current_get;
static uint32_t *(*volatile tls_getter)(void) = tls_value_get;

/* Resume keeps the thread pointer: TLS variables and k_current_get() */
ZTEST(xtensa_pm_s2ram, test_resume_keeps_tls)
{
	k_tid_t self = current_getter();

	*tls_getter() = 0xc0ffee01U;

	zassert_equal(suspend_irq_locked(power_off), 0);

	zassert_equal(current_getter(), self);
	zassert_equal(*tls_getter(), 0xc0ffee01U);
}
#endif

/* The save area is in the devicetree pm_s2ram region if there is one */
ZTEST(xtensa_pm_s2ram, test_save_area_placement)
{
#if DT_NODE_EXISTS(DT_NODELABEL(pm_s2ram))
	uintptr_t area = (uintptr_t)&xtensa_s2ram_area;
	uintptr_t start = DT_REG_ADDR(DT_NODELABEL(pm_s2ram));

	zassert_true((area >= start) && (area < (start + DT_REG_SIZE(DT_NODELABEL(pm_s2ram)))),
		     "save area at 0x%lx", area);
#else
	ztest_test_skip();
#endif
}

/* SoC power management hooks: suspend-to-RAM enters through power_off() */
void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(substate_id);

	if (state == PM_STATE_SUSPEND_TO_RAM) {
		pm_entry_ret = arch_pm_s2ram_suspend(power_off);
	}
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);

	pm_exit_calls = pm_exit_calls + 1U;
}

/*
 * Suspend-to-RAM entered from the idle thread through pm_state_force():
 * resume returns through the PM subsystem, which calls the exit hook.
 */
ZTEST(xtensa_pm_s2ram, test_resume_through_pm)
{
	const struct pm_state_info s2ram = {
		.state = PM_STATE_SUSPEND_TO_RAM,
	};

	pm_entry_ret = 1;
	pm_exit_calls = 0U;
	zassert_true(pm_state_force(0U, &s2ram));
	k_msleep(5);

	zassert_equal(pm_entry_ret, 0);
	zassert_equal(off_calls, 1U);
	zassert_equal(pm_exit_calls, 1U);
	check_interrupts();
}

static void reset_counts(void *fixture)
{
	ARG_UNUSED(fixture);
	off_calls = 0U;
	marked_in_off = false;
}

/* Only pm_state_force() enters the state */
static int lock_s2ram(void)
{
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
	return 0;
}
SYS_INIT(lock_s2ram, PRE_KERNEL_2, 0);

ZTEST_SUITE(xtensa_pm_s2ram, NULL, NULL, reset_counts, NULL, NULL);
