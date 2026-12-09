/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A user thread makes a syscall that switches threads from a nested call
 * chain. The frames of its callers, live in the register file, must keep
 * their registers, and the syscall must not write to the user stack.
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define DEPTH          6
#define SNAPSHOT_WORDS 512

static ZTEST_BMEM uintptr_t frame_sp[DEPTH];
static ZTEST_BMEM size_t snapshot_words;
static ZTEST_BMEM size_t changed_words;
static ZTEST_BMEM uint32_t bad_frames;

static ALWAYS_INLINE uintptr_t get_sp(void)
{
	uintptr_t sp;

	__asm__ volatile("mov %0, a1" : "=r"(sp));

	return sp;
}

/*
 * No call between the two loops: in user mode a call may itself spill a
 * caller frame to the user stack. The syscall is made directly for that
 * reason, as the k_sleep() wrapper calls xtensa_is_user_context() on cores
 * without THREADPTR.
 */
static void __noinline leaf(void)
{
	static ZTEST_BMEM uint32_t snapshot[SNAPSHOT_WORDS];
	static ZTEST_BMEM uint64_t sleep_ret;
	/* The callers' frames, from the save area right below the last one */
	volatile uint32_t *words = (volatile uint32_t *)(frame_sp[DEPTH - 1] - 16U);
	size_t n = (frame_sp[0] - (uintptr_t)words) / sizeof(uint32_t);
	union {
		struct {
			uintptr_t lo;
			uintptr_t hi;
		} split;
		k_timeout_t val;
	} timeout = {.val = K_TICKS(1)};
	size_t i;

	n = MIN(n, SNAPSHOT_WORDS);
	for (i = 0; i < n; i++) {
		snapshot[i] = words[i];
	}
	snapshot_words = n;

	/* Sleeping switches to another thread, which spills kernel windows */
	(void)arch_syscall_invoke3(timeout.split.lo, timeout.split.hi, (uintptr_t)&sleep_ret,
				   K_SYSCALL_K_SLEEP_TICKS);

	for (i = 0; i < n; i++) {
		if (words[i] != snapshot[i]) {
			changed_words++;
		}
	}
}

/* Body of each level, inlined so the sentinels are in its own frame */
static ALWAYS_INLINE void frame(uint32_t depth, void (*next)(void))
{
	uint32_t s0 = 0x5a000000U | depth;
	uint32_t s1 = 0xa5000000U | depth;
	uint32_t s2 = 0x3c000000U | depth;
	uint32_t s3 = 0xc3000000U | depth;

	/* Opaque to the compiler: kept in registers across the call below */
	__asm__ volatile("" : "+r"(s0), "+r"(s1), "+r"(s2), "+r"(s3));

	frame_sp[depth] = get_sp();
	next();

	__asm__ volatile("" : "+r"(s0), "+r"(s1), "+r"(s2), "+r"(s3));
	if ((s0 != (0x5a000000U | depth)) || (s1 != (0xa5000000U | depth)) ||
	    (s2 != (0x3c000000U | depth)) || (s3 != (0xc3000000U | depth))) {
		bad_frames |= BIT(depth);
	}
}

static void __noinline level5(void)
{
	frame(5U, leaf);
}

static void __noinline level4(void)
{
	frame(4U, level5);
}

static void __noinline level3(void)
{
	frame(3U, level4);
}

static void __noinline level2(void)
{
	frame(2U, level3);
}

static void __noinline level1(void)
{
	frame(1U, level2);
}

static void __noinline level0(void)
{
	frame(0U, level1);
}

ZTEST_USER(xtensa_user_windows, test_syscall_keeps_caller_windows)
{
	zassert_true(k_is_user_context(), "not running in user mode");

	level0();

	zassert_true(snapshot_words > (DEPTH * 4U), "user frames not found");
	zassert_equal(bad_frames, 0U, "caller registers lost in frames 0x%x", bad_frames);
	zassert_equal(changed_words, 0U, "syscall wrote %zu words of the user stack",
		      changed_words);
}

ZTEST_SUITE(xtensa_user_windows, NULL, NULL, NULL, NULL, NULL);
