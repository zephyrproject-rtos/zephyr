/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/mux.h>
#include <zephyr/ztest.h>

#include <fsl_device_registers.h>

#define CONSUMER            DT_NODELABEL(mux_consumer)
#define HSP0_LAST_CHANNEL   DT_NODELABEL(hsp0_last_channel)
#define HSP1_START_DISABLED DT_NODELABEL(hsp1_start_disabled)
#define WAKE_DISABLED       DT_NODELABEL(wake_disabled)
#define WAKE_LAST_CHANNEL   DT_NODELABEL(wake_last_channel)

#define TRGSYNC_CHANNEL_REG(node_id)                                                               \
	(((TRGSYNC_Type *)DT_REG_ADDR(DT_PARENT(node_id)))->CHANNEL[DT_REG_ADDR_RAW(node_id)])
#define HSP0_CHANNEL_CONFIG                                                                        \
	(TRGSYNC_CHANNEL_POL_SEL_MASK | TRGSYNC_CHANNEL_FUNC_CK_ENA_MASK |                         \
	 TRGSYNC_CHANNEL_FUNC_CK_MUX_MASK | TRGSYNC_CHANNEL_STRETCH_WIDTH(31U))

MUX_CONTROL_DT_SPEC_DEFINE(CONSUMER);
MUX_STATE_DT_SPEC_DEFINE(CONSUMER);

ZTEST(nxp_trgsync, test_channel_configuration)
{
	zassert_true(device_is_ready(DEVICE_DT_GET(DT_NODELABEL(trgsync0))));
	zassert_true(device_is_ready(DEVICE_DT_GET(DT_NODELABEL(trgsync1))));
	zassert_true(device_is_ready(DEVICE_DT_GET(DT_NODELABEL(trgsync2))));

	zassert_equal(TRGSYNC_CHANNEL_REG(HSP0_LAST_CHANNEL),
		      HSP0_CHANNEL_CONFIG | TRGSYNC_CHANNEL_CH_ENA_MASK);
	zassert_equal(TRGSYNC_CHANNEL_REG(HSP1_START_DISABLED), TRGSYNC_CHANNEL_POL_SEL_MASK);
	zassert_equal(TRGSYNC_CHANNEL_REG(WAKE_DISABLED) &
			      (TRGSYNC_CHANNEL_CH_ENA_MASK | TRGSYNC_CHANNEL_POL_SEL_MASK),
		      0U);
	zassert_equal(TRGSYNC_CHANNEL_REG(WAKE_LAST_CHANNEL),
		      TRGSYNC_CHANNEL_CH_ENA_MASK | TRGSYNC_CHANNEL_FUNC_CK_ENA_MASK |
			      TRGSYNC_CHANNEL_FUNC_CK_MUX_MASK | TRGSYNC_CHANNEL_STRETCH_WIDTH(3U));
}

ZTEST(nxp_trgsync, test_mux_state_preserves_configuration)
{
	const struct device *dev = MUX_CONTROL_DT_DEV_GET(CONSUMER);
	const struct mux_control *control = MUX_CONTROL_DT_GET(CONSUMER);
	uint32_t state;

	zassert_true(device_is_ready(dev));
	zassert_equal_ptr(MUX_STATE_DT_DEV_GET(CONSUMER), dev);

	zassert_ok(mux_control_set(dev, control, 0U));
	zassert_ok(mux_state_get(dev, control, &state));
	zassert_equal(state, 0U);
	zassert_equal(TRGSYNC_CHANNEL_REG(HSP0_LAST_CHANNEL), HSP0_CHANNEL_CONFIG);

	zassert_ok(mux_state_apply(dev, MUX_STATE_DT_GET(CONSUMER)));
	zassert_ok(mux_state_get(dev, control, &state));
	zassert_equal(state, 1U);
	zassert_equal(TRGSYNC_CHANNEL_REG(HSP0_LAST_CHANNEL),
		      HSP0_CHANNEL_CONFIG | TRGSYNC_CHANNEL_CH_ENA_MASK);
}

ZTEST(nxp_trgsync, test_mux_rejects_invalid_requests)
{
	const struct device *wake = DEVICE_DT_GET(DT_NODELABEL(trgsync2));
	const struct device *dev = MUX_CONTROL_DT_DEV_GET(CONSUMER);
	const uint32_t hsp_invalid = DT_REG_ADDR_RAW(HSP0_LAST_CHANNEL) + 1U;
	const uint32_t wake_invalid = DT_REG_ADDR_RAW(WAKE_LAST_CHANNEL) + 1U;
	const struct mux_control hsp_out_of_range = {.cells = &hsp_invalid, .len = 1U};
	const struct mux_control wake_out_of_range = {.cells = &wake_invalid, .len = 1U};
	const struct mux_control no_cells = {0};
	uint32_t state;

	zassert_true(device_is_ready(dev));
	zassert_true(device_is_ready(wake));

	zassert_equal(mux_control_set(dev, MUX_CONTROL_DT_GET(CONSUMER), 2U), -EINVAL);
	zassert_equal(mux_control_set(dev, &hsp_out_of_range, 1U), -EINVAL);
	zassert_equal(mux_control_set(wake, &wake_out_of_range, 1U), -EINVAL);
	zassert_equal(mux_state_get(wake, &wake_out_of_range, &state), -EINVAL);
	zassert_equal(mux_state_get(dev, &no_cells, &state), -EINVAL);
}

ZTEST(nxp_trgsync, test_mux_enable_requires_functional_clock)
{
	const struct device *dev = DEVICE_DT_GET(DT_PARENT(HSP1_START_DISABLED));
	const uint32_t channel = DT_REG_ADDR_RAW(HSP1_START_DISABLED);
	const struct mux_control control = {.cells = &channel, .len = 1U};

	zassert_true(device_is_ready(dev));

	zassert_equal(mux_control_set(dev, &control, 1U), -EIO);
	zassert_equal(TRGSYNC_CHANNEL_REG(HSP1_START_DISABLED), TRGSYNC_CHANNEL_POL_SEL_MASK);
	zassert_ok(mux_control_set(dev, &control, 0U));
}

ZTEST_SUITE(nxp_trgsync, NULL, NULL, NULL, NULL, NULL);
