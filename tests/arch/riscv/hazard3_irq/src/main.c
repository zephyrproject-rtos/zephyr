/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/ztest.h>

#define MEINEXT_INDEX_SHIFT 2
#define MEINEXT_NONE        (-1)
#define FIRST_IRQ           1
#define SECOND_IRQ          2
#define EXPECTED_IRQ_COUNT  2

extern void hazard_dispatch(void);

const int32_t *hazard_pending;
uint32_t hazard_enter_count;
uint32_t hazard_exit_count;

static unsigned int received[EXPECTED_IRQ_COUNT];
static unsigned int received_count;

static void record_irq(const void *arg)
{
	if (received_count < ARRAY_SIZE(received)) {
		received[received_count] = (uintptr_t)arg;
	}
	received_count++;
}

const struct _isr_table_entry hazard_table[] = {
	{(const void *)0, record_irq},
	{(const void *)FIRST_IRQ, record_irq},
	{(const void *)SECOND_IRQ, record_irq},
};

void hazard_invoke(unsigned int irq)
{
	record_irq((const void *)(uintptr_t)irq);
}

ZTEST(hazard3_irq, test_pending_irqs_survive_trace_hook)
{
	static const int32_t pending[] = {
		FIRST_IRQ << MEINEXT_INDEX_SHIFT,
		SECOND_IRQ << MEINEXT_INDEX_SHIFT,
		MEINEXT_NONE,
	};

	hazard_pending = pending;
	hazard_dispatch();

	zassert_equal(received_count, EXPECTED_IRQ_COUNT);
	zassert_equal(received[0], FIRST_IRQ, "Tracing corrupted first IRQ");
	zassert_equal(received[1], SECOND_IRQ, "Tracing corrupted next IRQ");
	zassert_equal(hazard_enter_count, EXPECTED_IRQ_COUNT);
	zassert_equal(hazard_exit_count, EXPECTED_IRQ_COUNT);
	zassert_equal_ptr(hazard_pending, pending + ARRAY_SIZE(pending));
}

ZTEST(hazard3_irq, test_no_pending_irq)
{
	static const int32_t pending[] = {MEINEXT_NONE};

	hazard_pending = pending;
	hazard_dispatch();

	zassert_equal(received_count, 0);
	zassert_equal(hazard_enter_count, 0);
	zassert_equal(hazard_exit_count, 0);
	zassert_equal_ptr(hazard_pending, pending + ARRAY_SIZE(pending));
}

static void before_test(void *fixture)
{
	ARG_UNUSED(fixture);
	hazard_enter_count = 0;
	hazard_exit_count = 0;
	received_count = 0;
	memset(received, 0, sizeof(received));
}

ZTEST_SUITE(hazard3_irq, NULL, NULL, before_test, NULL, NULL);
