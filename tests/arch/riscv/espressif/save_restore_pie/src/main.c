/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <string.h>

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/ztest.h>
#include <pie_context.h>

#ifdef CONFIG_USERSPACE
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/ztest_error_hook.h>

#include "test_syscalls.h"
#endif

#define STACK_SIZE         2048
#define NUM_THREADS        4
#define YIELD_ITERATIONS   10
#define PREEMPT_ITERATIONS 100
#define HWLP_LOW_COUNT     2000000U
#define HWLP_HIGH_COUNT    1000U

struct pie_regs {
	uint8_t q[8][16];
	uint8_t qacc[4][16];
	uint8_t ua_state[16];
	uint8_t xacc[5];
	uint8_t sar_bytes_fft;
	uint8_t sar;
	uint8_t reserved;
} __aligned(16);

BUILD_ASSERT(offsetof(struct pie_regs, qacc) == 128);
BUILD_ASSERT(offsetof(struct pie_regs, ua_state) == 192);
BUILD_ASSERT(offsetof(struct pie_regs, xacc) == 208);
BUILD_ASSERT(offsetof(struct pie_regs, sar_bytes_fft) == 213);
BUILD_ASSERT(offsetof(struct pie_regs, sar) == 214);

struct hwlp_regs {
	uint32_t start0;
	uint32_t end0;
	uint32_t count0;
	uint32_t start1;
	uint32_t end1;
	uint32_t count1;
};

struct test_ctx {
	struct pie_regs pie;
	struct hwlp_regs hwlp;
};

extern void pie_set(const struct pie_regs *regs);
extern void pie_get(struct pie_regs *regs);
extern void hwlp_unused(void);
extern uint32_t hwlp_run(uint32_t count);

K_THREAD_STACK_ARRAY_DEFINE(thread_stack, NUM_THREADS, STACK_SIZE);
static struct k_thread thread[NUM_THREADS];
static atomic_t preempt_done;

static void hwlp_set(const struct hwlp_regs *regs)
{
	csr_write(ESP_CSR_LOOP0_START, regs->start0);
	csr_write(ESP_CSR_LOOP0_END, regs->end0);
	csr_write(ESP_CSR_LOOP0_COUNT, regs->count0);
	csr_write(ESP_CSR_LOOP1_START, regs->start1);
	csr_write(ESP_CSR_LOOP1_END, regs->end1);
	csr_write(ESP_CSR_LOOP1_COUNT, regs->count1);
}

static void hwlp_get(struct hwlp_regs *regs)
{
	regs->start0 = csr_read(ESP_CSR_LOOP0_START);
	regs->end0 = csr_read(ESP_CSR_LOOP0_END);
	regs->count0 = csr_read(ESP_CSR_LOOP0_COUNT);
	regs->start1 = csr_read(ESP_CSR_LOOP1_START);
	regs->end1 = csr_read(ESP_CSR_LOOP1_END);
	regs->count1 = csr_read(ESP_CSR_LOOP1_COUNT);
}

static void ctx_fill(struct test_ctx *ctx, uint8_t pattern)
{
	uint32_t base = (uint32_t)(uintptr_t)hwlp_unused + (pattern & 0x7U) * 8U;
	uint8_t *byte = (uint8_t *)&ctx->pie;

	for (size_t i = 0; i < offsetof(struct pie_regs, sar_bytes_fft); i++) {
		byte[i] = (uint8_t)(pattern + i);
	}

	ctx->pie.sar_bytes_fft = (uint8_t)(((pattern & 0xFU) << 4) | ((pattern + 1U) & 0x7U));
	ctx->pie.sar = pattern & 0x3FU;
	ctx->pie.reserved = 0U;

	ctx->hwlp.start0 = base;
	ctx->hwlp.end0 = base + 4U;
	ctx->hwlp.count0 = 0x100U + pattern;
	ctx->hwlp.start1 = base + 8U;
	ctx->hwlp.end1 = base + 12U;
	ctx->hwlp.count1 = 0x200U + pattern;
}

static void ctx_set(const struct test_ctx *ctx)
{
	pie_set(&ctx->pie);
	hwlp_set(&ctx->hwlp);
}

static void pie_check(const struct pie_regs *expected)
{
	struct pie_regs pie;

	pie_get(&pie);

	zassert_mem_equal(pie.q, expected->q, sizeof(pie.q), "Q registers corrupted");
	zassert_mem_equal(pie.qacc, expected->qacc, sizeof(pie.qacc), "QACC corrupted");
	zassert_mem_equal(pie.ua_state, expected->ua_state, sizeof(pie.ua_state),
			  "UA_STATE corrupted");
	zassert_mem_equal(pie.xacc, expected->xacc, sizeof(pie.xacc), "XACC corrupted");
	zassert_equal(pie.sar_bytes_fft, expected->sar_bytes_fft,
		      "SAR_BYTES or FFT_BIT_WIDTH corrupted");
	zassert_equal(pie.sar, expected->sar, "SAR corrupted");
}

static void ctx_check(const struct test_ctx *expected)
{
	struct hwlp_regs hwlp;

	pie_check(&expected->pie);
	hwlp_get(&hwlp);

	zassert_mem_equal(&hwlp, &expected->hwlp, sizeof(hwlp), "HWLP registers corrupted");
}

ZTEST(riscv_esp_pie, test_roundtrip)
{
	struct test_ctx ctx;

	ctx_fill(&ctx, 0x3c);
	ctx_set(&ctx);
	ctx_check(&ctx);

	zassert_equal(hwlp_run(HWLP_HIGH_COUNT), HWLP_HIGH_COUNT, "Hardware loop broken");
}

static void dirty_entry(void *p1, void *p2, void *p3)
{
	struct test_ctx ctx;

	ctx_fill(&ctx, 0x77);
	ctx_set(&ctx);
}

static void zeroed_entry(void *p1, void *p2, void *p3)
{
	struct test_ctx zero;

	(void)memset(&zero, 0, sizeof(zero));
	ctx_check(&zero);
}

ZTEST(riscv_esp_pie, test_new_thread_zeroed)
{
	k_thread_create(&thread[0], thread_stack[0], STACK_SIZE, dirty_entry, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_thread_join(&thread[0], K_FOREVER);

	k_thread_create(&thread[0], thread_stack[0], STACK_SIZE, zeroed_entry, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_thread_join(&thread[0], K_FOREVER);
}

static void yield_entry(void *p1, void *p2, void *p3)
{
	uint32_t index = POINTER_TO_UINT(p1);
	struct test_ctx ctx;

	if (index < (NUM_THREADS - 1U)) {
		k_thread_start(&thread[index + 1U]);
	}

	ctx_fill(&ctx, (uint8_t)(index + 1U));
	ctx_set(&ctx);

	for (uint32_t i = 0; i < YIELD_ITERATIONS; i++) {
		k_yield();
		ctx_check(&ctx);
	}
}

ZTEST(riscv_esp_pie, test_yield)
{
	int priority = k_thread_priority_get(k_current_get());

	for (uint32_t i = 0; i < NUM_THREADS; i++) {
		k_thread_create(&thread[i], thread_stack[i], STACK_SIZE, yield_entry,
				UINT_TO_POINTER(i), NULL, NULL, priority - 1, 0, K_FOREVER);
	}

	k_thread_start(&thread[0]);

	for (uint32_t i = 0; i < NUM_THREADS; i++) {
		k_thread_join(&thread[i], K_FOREVER);
	}
}

static void preempt_low_entry(void *p1, void *p2, void *p3)
{
	struct test_ctx ctx;

	ctx_fill(&ctx, 0x5a);
	ctx_set(&ctx);

	while (atomic_get(&preempt_done) == 0) {
		ctx_check(&ctx);
	}
}

static void preempt_high_entry(void *p1, void *p2, void *p3)
{
	struct test_ctx ctx;

	ctx_fill(&ctx, 0xa5);

	for (uint32_t i = 0; i < PREEMPT_ITERATIONS; i++) {
		k_sleep(K_MSEC(1));
		ctx_set(&ctx);
		ctx_check(&ctx);
	}

	atomic_set(&preempt_done, 1);
}

ZTEST(riscv_esp_pie, test_preemption)
{
	atomic_set(&preempt_done, 0);

	k_thread_create(&thread[0], thread_stack[0], STACK_SIZE, preempt_low_entry, NULL, NULL,
			NULL, K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	k_thread_create(&thread[1], thread_stack[1], STACK_SIZE, preempt_high_entry, NULL, NULL,
			NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	k_thread_join(&thread[1], K_FOREVER);
	k_thread_join(&thread[0], K_FOREVER);
}

static void hwlp_low_entry(void *p1, void *p2, void *p3)
{
	while (atomic_get(&preempt_done) == 0) {
		zassert_equal(hwlp_run(HWLP_LOW_COUNT), HWLP_LOW_COUNT,
			      "Preempted hardware loop broken");
	}
}

static void hwlp_high_entry(void *p1, void *p2, void *p3)
{
	for (uint32_t i = 0; i < PREEMPT_ITERATIONS; i++) {
		k_sleep(K_MSEC(1));
		zassert_equal(hwlp_run(HWLP_HIGH_COUNT), HWLP_HIGH_COUNT,
			      "Preempting hardware loop broken");
	}

	atomic_set(&preempt_done, 1);
}

ZTEST(riscv_esp_pie, test_hwlp_preemption)
{
	atomic_set(&preempt_done, 0);

	k_thread_create(&thread[0], thread_stack[0], STACK_SIZE, hwlp_low_entry, NULL, NULL, NULL,
			K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
	k_thread_create(&thread[1], thread_stack[1], STACK_SIZE, hwlp_high_entry, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	k_thread_join(&thread[1], K_FOREVER);
	k_thread_join(&thread[0], K_FOREVER);
}

#ifdef CONFIG_USERSPACE
uint32_t z_impl_test_hwlp_body(uint32_t count)
{
	return hwlp_run(count);
}

static inline uint32_t z_vrfy_test_hwlp_body(uint32_t count)
{
	return z_impl_test_hwlp_body(count);
}
#include <zephyr/syscalls/test_hwlp_body_mrsh.c>

uint32_t z_impl_test_caller_hwlp_state(void)
{
	return ESP_COPROC_STATE_OFF;
}

static inline uint32_t z_vrfy_test_caller_hwlp_state(void)
{
	const struct arch_esf *esf = _current->syscall_frame;

	return esf->soc_context.hwlp_state;
}
#include <zephyr/syscalls/test_caller_hwlp_state_mrsh.c>

void z_impl_test_pie_body(void)
{
	static struct test_ctx ctx;

	ctx_fill(&ctx, 0xe1);
	pie_set(&ctx.pie);
}

static inline void z_vrfy_test_pie_body(void)
{
	z_impl_test_pie_body();
}
#include <zephyr/syscalls/test_pie_body_mrsh.c>

static ZTEST_BMEM bool user_done;

static void mixed_entry(void *p1, void *p2, void *p3)
{
	struct test_ctx ctx;

	ctx_fill(&ctx, (uint8_t)POINTER_TO_UINT(p1));
	pie_set(&ctx.pie);

	for (uint32_t i = 0; i < YIELD_ITERATIONS; i++) {
		zassert_equal(hwlp_run(HWLP_HIGH_COUNT), HWLP_HIGH_COUNT, "Hardware loop broken");
		k_yield();
		pie_check(&ctx.pie);
	}
}

ZTEST(riscv_esp_pie, test_user_mixed)
{
	int priority = k_thread_priority_get(k_current_get());

	k_thread_create(&thread[0], thread_stack[0], STACK_SIZE, mixed_entry, UINT_TO_POINTER(0x21),
			NULL, NULL, priority - 1, K_USER, K_FOREVER);
	k_thread_create(&thread[1], thread_stack[1], STACK_SIZE, mixed_entry, UINT_TO_POINTER(0x42),
			NULL, NULL, priority - 1, 0, K_FOREVER);

	k_thread_start(&thread[0]);
	k_thread_start(&thread[1]);
	k_thread_join(&thread[0], K_FOREVER);
	k_thread_join(&thread[1], K_FOREVER);
}

static void syscall_hwlp_entry(void *p1, void *p2, void *p3)
{
	zassert_equal(test_hwlp_body(HWLP_HIGH_COUNT), HWLP_HIGH_COUNT, "Hardware loop broken");
	zassert_equal(test_caller_hwlp_state(), ESP_COPROC_STATE_OFF,
		      "Hardware loops left enabled by the system call");
	user_done = true;
}

ZTEST(riscv_esp_pie, test_user_syscall_hwlp)
{
	user_done = false;

	k_thread_create(&thread[0], thread_stack[0], STACK_SIZE, syscall_hwlp_entry, NULL, NULL,
			NULL, K_PRIO_PREEMPT(1), K_USER, K_NO_WAIT);
	k_thread_join(&thread[0], K_FOREVER);

	zassert_true(user_done, "User thread did not complete");
}

static void syscall_pie_entry(void *p1, void *p2, void *p3)
{
	struct test_ctx ctx;

	ctx_fill(&ctx, 0x1e);
	pie_set(&ctx.pie);
	ztest_set_fault_valid(true);
	test_pie_body();
	user_done = true;
}

ZTEST(riscv_esp_pie, test_user_syscall_pie)
{
	user_done = false;

	k_thread_create(&thread[0], thread_stack[0], STACK_SIZE, syscall_pie_entry, NULL, NULL,
			NULL, K_PRIO_PREEMPT(1), K_USER, K_NO_WAIT);
	k_thread_join(&thread[0], K_FOREVER);

	zassert_false(user_done, "PIE allowed in a system call of a user thread");
}
#endif /* CONFIG_USERSPACE */

ZTEST_SUITE(riscv_esp_pie, NULL, NULL, NULL, NULL, NULL);
