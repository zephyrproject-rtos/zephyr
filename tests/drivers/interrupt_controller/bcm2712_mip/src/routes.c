/*
 * Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/interrupt_controller/intc_rp1.h>
#include <zephyr/drivers/interrupt_controller/msi_proxy.h>
#include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>
#include <zephyr/fff.h>
#include <zephyr/ztest.h>

/* The native test calls the BCM2712 IRQ hooks directly. */
void z_soc_irq_enable(unsigned int irq);
void z_soc_irq_disable(unsigned int irq);
int z_soc_irq_is_enabled(unsigned int irq);
void z_soc_irq_priority_set(unsigned int irq, unsigned int prio, unsigned int flags);
void z_soc_irq_eoi(unsigned int irq);

DEFINE_FFF_GLOBALS;

FAKE_VOID_FUNC(arm_gic_irq_enable, unsigned int);
FAKE_VOID_FUNC(arm_gic_irq_disable, unsigned int);
FAKE_VALUE_FUNC(bool, arm_gic_irq_is_enabled, unsigned int);
FAKE_VOID_FUNC(arm_gic_irq_set_priority, unsigned int, unsigned int, unsigned int);
FAKE_VOID_FUNC(arm_gic_eoi, unsigned int);

FAKE_VOID_FUNC(rp1_irq_enable, const struct device *, unsigned int);
FAKE_VOID_FUNC(rp1_irq_disable, const struct device *, unsigned int);
FAKE_VALUE_FUNC(int, rp1_irq_is_enabled, const struct device *, unsigned int);
FAKE_VOID_FUNC(rp1_irq_eoi, const struct device *, unsigned int);

FAKE_VALUE_FUNC(int, fake_mip_enable, const struct device *, unsigned int);
FAKE_VOID_FUNC(fake_mip_disable, const struct device *, unsigned int);

static DEVICE_API(msi_proxy, fake_mip_api) = {
	.enable = fake_mip_enable,
	.disable = fake_mip_disable,
};

DEVICE_DT_DEFINE(DT_NODELABEL(test_route_mip), NULL, NULL, NULL, NULL, POST_KERNEL, 0,
		 &fake_mip_api);
DEVICE_DT_DEFINE(DT_NODELABEL(test_route_mip1), NULL, NULL, NULL, NULL, POST_KERNEL, 0,
		 &fake_mip_api);
DEVICE_DT_DEFINE(DT_NODELABEL(test_rp1), NULL, NULL, NULL, NULL, POST_KERNEL, 0, NULL);

BUILD_ASSERT(DT_IRQN(DT_NODELABEL(test_client)) == 192U);

static void routes_before(void *fixture)
{
	ARG_UNUSED(fixture);
	RESET_FAKE(arm_gic_irq_enable);
	RESET_FAKE(arm_gic_irq_disable);
	RESET_FAKE(arm_gic_irq_is_enabled);
	RESET_FAKE(arm_gic_irq_set_priority);
	RESET_FAKE(arm_gic_eoi);
	RESET_FAKE(rp1_irq_enable);
	RESET_FAKE(rp1_irq_disable);
	RESET_FAKE(rp1_irq_is_enabled);
	RESET_FAKE(rp1_irq_eoi);
	RESET_FAKE(fake_mip_enable);
	RESET_FAKE(fake_mip_disable);
	FFF_RESET_HISTORY();
}

static void routes_after(void *fixture)
{
	ARG_UNUSED(fixture);
	DEVICE_DT_GET(DT_NODELABEL(test_rp1))->state->initialized = true;
}

static void assert_mip_route_cycle(const struct device *mip, unsigned int irq, unsigned int channel,
				   bool with_rp1, unsigned int local, unsigned int rp1_call_count)
{
	const struct device *rp1 = DEVICE_DT_GET(DT_NODELABEL(test_rp1));

	FFF_RESET_HISTORY();
	z_soc_irq_enable(irq);
	zassert_equal(fff.call_history_idx, with_rp1 ? 4U : 3U);
	zassert_equal(fff.call_history[1], (fff_function_t)arm_gic_irq_enable);
	zassert_equal(fff.call_history[2], (fff_function_t)fake_mip_enable);
	zassert_equal(arm_gic_irq_enable_fake.arg0_val, irq);
	zassert_equal_ptr(fake_mip_enable_fake.arg0_val, mip);
	zassert_equal(fake_mip_enable_fake.arg1_val, channel);
	if (with_rp1) {
		zassert_equal(fff.call_history[3], (fff_function_t)rp1_irq_enable);
		zassert_equal(rp1_irq_enable_fake.call_count, rp1_call_count);
		zassert_equal_ptr(rp1_irq_enable_fake.arg0_val, rp1);
		zassert_equal(rp1_irq_enable_fake.arg1_val, local);
	}

	zassert_true(z_soc_irq_is_enabled(irq));
	if (with_rp1) {
		zassert_equal(rp1_irq_is_enabled_fake.arg1_val, local);
	}

	z_soc_irq_priority_set(irq, 3U, IRQ_TYPE_LEVEL);
	zassert_equal(arm_gic_irq_set_priority_fake.arg0_val, irq);
	zassert_equal(arm_gic_irq_set_priority_fake.arg1_val, 3U);
	zassert_equal(arm_gic_irq_set_priority_fake.arg2_val, IRQ_TYPE_EDGE);

	FFF_RESET_HISTORY();
	z_soc_irq_eoi(irq);
	zassert_equal(arm_gic_eoi_fake.arg0_val, irq);
	if (with_rp1) {
		zassert_equal(fff.call_history_idx, 2U);
		zassert_equal(fff.call_history[0], (fff_function_t)rp1_irq_eoi);
		zassert_equal(fff.call_history[1], (fff_function_t)arm_gic_eoi);
		zassert_equal(rp1_irq_eoi_fake.call_count, rp1_call_count);
		zassert_equal(rp1_irq_eoi_fake.arg1_val, local);
	}

	FFF_RESET_HISTORY();
	z_soc_irq_disable(irq);
	if (with_rp1) {
		zassert_equal(fff.call_history_idx, 3U);
		zassert_equal(fff.call_history[0], (fff_function_t)rp1_irq_disable);
		zassert_equal(fff.call_history[1], (fff_function_t)fake_mip_disable);
		zassert_equal(fff.call_history[2], (fff_function_t)arm_gic_irq_disable);
		zassert_equal(rp1_irq_disable_fake.call_count, rp1_call_count);
		zassert_equal(rp1_irq_disable_fake.arg1_val, local);
	} else {
		zassert_equal(fff.call_history_idx, 2U);
		zassert_equal(fff.call_history[0], (fff_function_t)fake_mip_disable);
		zassert_equal(fff.call_history[1], (fff_function_t)arm_gic_irq_disable);
	}
	zassert_equal_ptr(fake_mip_disable_fake.arg0_val, mip);
	zassert_equal(fake_mip_disable_fake.arg1_val, channel);
	zassert_equal(arm_gic_irq_disable_fake.arg0_val, irq);
}

ZTEST(bcm2712_routes, test_nonzero_channel_base)
{
	const struct device *mip = DEVICE_DT_GET(DT_NODELABEL(test_route_mip));
	const struct {
		unsigned int irq;
		unsigned int local;
		unsigned int channel;
	} cases[] = {{193U, 26U, 31U}, {192U, 25U, 32U}, {195U, 27U, 35U}};

	zassert_true(device_is_ready(DEVICE_DT_GET(DT_NODELABEL(test_rp1))));
	rp1_irq_is_enabled_fake.return_val = 1;
	arm_gic_irq_is_enabled_fake.return_val = true;

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		assert_mip_route_cycle(mip, cases[i].irq, cases[i].channel, true, cases[i].local,
				       i + 1U);
	}

	z_soc_irq_enable(194U);
	zassert_equal(arm_gic_irq_enable_fake.arg0_val, 194U);
	zassert_equal(rp1_irq_enable_fake.call_count, ARRAY_SIZE(cases));
	zassert_equal(fake_mip_enable_fake.call_count, ARRAY_SIZE(cases));

	z_soc_irq_eoi(27U);
	zassert_equal(rp1_irq_eoi_fake.call_count, ARRAY_SIZE(cases));
	zassert_equal(arm_gic_eoi_fake.arg0_val, 27U);
}

ZTEST(bcm2712_routes, test_mip_routes_without_local_source)
{
	const struct {
		const struct device *mip;
		unsigned int irq;
		unsigned int channel;
	} cases[] = {
		{DEVICE_DT_GET(DT_NODELABEL(test_route_mip)), 199U, 36U},
		{DEVICE_DT_GET(DT_NODELABEL(test_route_mip1)), 260U, 47U},
		{DEVICE_DT_GET(DT_NODELABEL(test_route_mip1)), 272U, 32U},
	};

	DEVICE_DT_GET(DT_NODELABEL(test_rp1))->state->initialized = false;
	arm_gic_irq_is_enabled_fake.return_val = true;

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		assert_mip_route_cycle(cases[i].mip, cases[i].irq, cases[i].channel, false, 0U, 0U);
	}

	zassert_equal(rp1_irq_enable_fake.call_count, 0U);
	zassert_equal(rp1_irq_is_enabled_fake.call_count, 0U);
	zassert_equal(rp1_irq_eoi_fake.call_count, 0U);
	zassert_equal(rp1_irq_disable_fake.call_count, 0U);
}

ZTEST(bcm2712_routes, test_mip_enable_failure)
{
	fake_mip_enable_fake.return_val = -EINVAL;

	z_soc_irq_enable(192U);

	zassert_equal(arm_gic_irq_enable_fake.call_count, 1U);
	zassert_equal(fake_mip_enable_fake.call_count, 1U);
	zassert_equal(rp1_irq_enable_fake.call_count, 0U);
	zassert_equal(arm_gic_irq_disable_fake.call_count, 1U);
	zassert_equal(arm_gic_irq_disable_fake.arg0_val, 192U);

	arm_gic_irq_is_enabled_fake.return_val = true;
	z_soc_irq_enable(192U);

	zassert_equal(fake_mip_enable_fake.call_count, 2U);
	zassert_equal(rp1_irq_enable_fake.call_count, 0U);
	zassert_equal(arm_gic_irq_disable_fake.call_count, 1U);
}

ZTEST(bcm2712_routes, test_controller_not_ready)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(test_rp1));

	dev->state->initialized = false;
	zassert_false(device_is_ready(dev));

	z_soc_irq_enable(192U);
	z_soc_irq_disable(192U);
	zassert_false(z_soc_irq_is_enabled(192U));
	z_soc_irq_priority_set(192U, 3U, IRQ_TYPE_LEVEL);
	z_soc_irq_eoi(192U);

	zassert_equal(rp1_irq_enable_fake.call_count, 0U);
	zassert_equal(rp1_irq_disable_fake.call_count, 0U);
	zassert_equal(rp1_irq_is_enabled_fake.call_count, 0U);
	zassert_equal(rp1_irq_eoi_fake.call_count, 0U);
	zassert_equal(fake_mip_enable_fake.call_count, 0U);
	zassert_equal(fake_mip_disable_fake.call_count, 0U);
	zassert_equal(arm_gic_irq_enable_fake.call_count, 0U);
	zassert_equal(arm_gic_irq_disable_fake.call_count, 0U);
	zassert_equal(arm_gic_irq_is_enabled_fake.call_count, 0U);
	zassert_equal(arm_gic_irq_set_priority_fake.call_count, 1U);
	zassert_equal(arm_gic_irq_set_priority_fake.arg0_val, 192U);
	zassert_equal(arm_gic_irq_set_priority_fake.arg1_val, 3U);
	zassert_equal(arm_gic_irq_set_priority_fake.arg2_val, IRQ_TYPE_EDGE);
	zassert_equal(arm_gic_eoi_fake.call_count, 1U);
	zassert_equal(arm_gic_eoi_fake.arg0_val, 192U);

	z_soc_irq_enable(194U);
	zassert_equal(arm_gic_irq_enable_fake.call_count, 1U);
	zassert_equal(arm_gic_irq_enable_fake.arg0_val, 194U);

	dev->state->initialized = true;
	z_soc_irq_enable(192U);
	zassert_equal(arm_gic_irq_enable_fake.call_count, 2U);
	zassert_equal(arm_gic_irq_enable_fake.arg0_val, 192U);
	zassert_equal(fake_mip_enable_fake.call_count, 1U);
	zassert_equal(rp1_irq_enable_fake.call_count, 1U);
	zassert_equal(arm_gic_irq_set_priority_fake.call_count, 1U);
}

ZTEST_SUITE(bcm2712_routes, NULL, NULL, routes_before, routes_after, NULL);
