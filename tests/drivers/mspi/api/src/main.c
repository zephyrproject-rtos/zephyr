/*
 * Copyright (c) 2024 Ambiq Micro Inc. <www.ambiq.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/drivers/mspi_emul.h>
#include <zephyr/ztest.h>

#define TEST_MSPI_REINIT    1

#define MSPI_BUS_NODE       DT_ALIAS(mspi0)

/* add else if for other SoC platforms */
#if defined(CONFIG_SOC_POSIX)
typedef struct mspi_timing_cfg mspi_timing_cfg;
typedef enum mspi_timing_param mspi_timing_param;
#define MSPI_PORT 0
#elif defined(CONFIG_SOC_FAMILY_AMBIQ)
#include "mspi_ambiq.h"
typedef struct mspi_ambiq_timing_cfg mspi_timing_cfg;
typedef enum mspi_ambiq_timing_param mspi_timing_param;
#define MSPI_PORT ((DT_REG_ADDR(MSPI_BUS_NODE) - MSPI0_BASE) / (MSPI1_BASE - MSPI0_BASE))
#else
#define MSPI_PORT 0
#endif

static const struct device *mspi_devices[] = {
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(MSPI_BUS_NODE, DEVICE_DT_GET, (,))
};

static struct gpio_dt_spec ce_gpios[] = MSPI_CE_GPIOS_DT_SPEC_GET(MSPI_BUS_NODE);

#if TEST_MSPI_REINIT
struct mspi_cfg hardware_cfg = {
	.channel_num              = MSPI_PORT,
	.op_mode                  = DT_ENUM_IDX_OR(MSPI_BUS_NODE, op_mode, MSPI_OP_MODE_CONTROLLER),
	.duplex                   = DT_ENUM_IDX_OR(MSPI_BUS_NODE, duplex, MSPI_HALF_DUPLEX),
	.dqs_support              = DT_PROP_OR(MSPI_BUS_NODE, dqs_support, false),
	.ce_group                 = ce_gpios,
	.num_ce_gpios             = ARRAY_SIZE(ce_gpios),
	.sw_multi_periph          = DT_PROP(MSPI_BUS_NODE, software_multiperipheral),
	.num_periph               = DT_CHILD_NUM(MSPI_BUS_NODE),
	.max_freq                 = DT_PROP(MSPI_BUS_NODE, clock_frequency),
	.re_init                  = true,
};
#endif


static const struct mspi_dev_id dev_id[] = {
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(MSPI_BUS_NODE, MSPI_DEVICE_ID_DT, (,))
};

static struct mspi_dev_cfg device_cfg[] = {
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(MSPI_BUS_NODE, MSPI_DEVICE_CONFIG_DT, (,))
};

#if CONFIG_MSPI_MEMMAP
static struct mspi_memmap_cfg memmap_cfg[] = {
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(MSPI_BUS_NODE, MSPI_MEMMAP_CONFIG_DT, (,))
};
#endif

#if CONFIG_MSPI_SCRAMBLE
static struct mspi_scramble_cfg scramble_cfg[] = {
	DT_FOREACH_CHILD_STATUS_OKAY_SEP(MSPI_BUS_NODE, MSPI_SCRAMBLE_CONFIG_DT, (,))
};
#endif

#if DT_NODE_HAS_COMPAT(MSPI_BUS_NODE, zephyr_mspi_emul_controller)
ZTEST(mspi_api, test_ce_selection)
{
	/* An all-zero selector requests active-high CE0 even with an active-low GPIO. */
	zassert_equal(dev_id[0].ce.ce_mode, MSPI_CE_MODE_HARDWARE);
	zassert_equal(dev_id[0].ce.ce_num, 0);
	zassert_equal(dev_id[0].ce.ce_polarity, MSPI_CE_ACTIVE_HIGH);
	zassert_equal(dev_id[0].ce.ce_polarity, GPIO_ACTIVE_HIGH);
	zassert_equal(dev_id[0].ce.ce_gpio.pin, 5);
	zassert_equal(dev_id[0].ce.ce_gpio.dt_flags, GPIO_ACTIVE_LOW);

	/* The device GPIO overrides the controller entry, including its flags. */
	zassert_equal(dev_id[1].dev_idx, 1);
	zassert_equal(dev_id[1].ce.ce_mode, MSPI_CE_MODE_GPIO);
	zassert_equal(dev_id[1].ce.ce_gpio.pin, 7);
	zassert_equal(dev_id[1].ce.ce_gpio.dt_flags, GPIO_ACTIVE_HIGH);
	zassert_equal(ce_gpios[1].pin, 7);

	/* Omitted hardware polarity defaults to active low independently of GPIO flags. */
	zassert_equal(dev_id[1].ce.ce_polarity, MSPI_CE_ACTIVE_LOW);
	zassert_equal(dev_id[1].ce.ce_polarity, GPIO_ACTIVE_LOW);
}

ZTEST(mspi_api, test_device_switch)
{
	const struct device *bus = DEVICE_DT_GET(MSPI_BUS_NODE);

	zassert_ok(mspi_dev_config(bus, &dev_id[0], MSPI_DEVICE_CONFIG_ALL, &device_cfg[0]));

	/* NONE cannot switch from the hardware CE device to the GPIO CE device. */
	zassert_equal(mspi_dev_config(bus, &dev_id[1], MSPI_DEVICE_CONFIG_NONE, NULL), -ESTALE);
	zassert_ok(mspi_dev_config(bus, &dev_id[0], MSPI_DEVICE_CONFIG_NONE, NULL));
	zassert_ok(mspi_get_channel_status(bus, 0));

	/* A partial configuration cannot switch CE after release. */
	zassert_equal(mspi_dev_config(bus, &dev_id[1], MSPI_DEVICE_CONFIG_IO_MODE,
				      &device_cfg[1]), -EINVAL);
	zassert_ok(mspi_dev_config(bus, &dev_id[1], MSPI_DEVICE_CONFIG_ALL, &device_cfg[1]));
	zassert_ok(mspi_dev_config(bus, &dev_id[1], MSPI_DEVICE_CONFIG_CE_TIMING, &device_cfg[1]));
	zassert_ok(mspi_get_channel_status(bus, 0));
}

ZTEST(mspi_api, test_ce_timing)
{
	const struct mspi_ce_timing *timing = &device_cfg[0].ce_timing;

	zassert_equal(timing->t_ce_setup, 2000);
	zassert_equal(timing->t_ce_hold, 2000);
	zassert_equal(timing->t_ce_min_inact, 10000000000ULL);
	zassert_equal(timing->t_ce_max_act, 10);

	/* The second device omits mspi-ce-timing. */
	timing = &device_cfg[1].ce_timing;
	zassert_equal(timing->t_ce_setup, 0);
	zassert_equal(timing->t_ce_hold, 0);
	zassert_equal(timing->t_ce_min_inact, 0);
	zassert_equal(timing->t_ce_max_act, 0);
}
#endif

ZTEST(mspi_api, test_mspi_api)
{
	int ret = 0;
	const struct device *mspi_bus = DEVICE_DT_GET(MSPI_BUS_NODE);

	zassert_true(device_is_ready(mspi_bus), "mspi_bus is not ready");

#if TEST_MSPI_REINIT
	const struct mspi_dt_spec spec = {
		.bus    = mspi_bus,
		.config = hardware_cfg,
	};

	ret = mspi_config(&spec);
	zassert_equal(ret, 0, "mspi_config failed.");
	zassert_equal(mspi_dev_config(mspi_bus, &dev_id[0], MSPI_DEVICE_CONFIG_NONE, NULL),
		      -ESTALE);
#endif

	for (int dev_idx = 0; dev_idx < ARRAY_SIZE(mspi_devices); ++dev_idx) {

		zassert_true(device_is_ready(mspi_devices[dev_idx]), "mspi_device is not ready");

		ret = mspi_dev_config(mspi_bus, &dev_id[dev_idx],
				      MSPI_DEVICE_CONFIG_ALL, &device_cfg[dev_idx]);
		zassert_equal(ret, 0, "mspi_dev_config failed.");
		zassert_ok(mspi_dev_config(mspi_bus, &dev_id[dev_idx],
					   MSPI_DEVICE_CONFIG_NONE, NULL));

#if CONFIG_MSPI_MEMMAP
		ret = mspi_memmap_config(mspi_bus, &dev_id[dev_idx], &memmap_cfg[dev_idx]);
		zassert_equal(ret, 0, "mspi_memmap_config failed.");
#endif

#if CONFIG_MSPI_SCRAMBLE
		ret = mspi_scramble_config(mspi_bus, &dev_id[dev_idx], &scramble_cfg[dev_idx]);
		zassert_equal(ret, 0, "mspi_scramble_config failed.");
#endif

#if CONFIG_MSPI_TIMING
		mspi_timing_cfg timing_cfg;
		mspi_timing_param timing_cfg_mask = 0;

		ret = mspi_timing_config(mspi_bus, &dev_id[dev_idx], timing_cfg_mask, &timing_cfg);
		zassert_equal(ret, 0, "mspi_timing_config failed.");
#endif

		ret = mspi_register_callback(mspi_bus, &dev_id[dev_idx],
					     MSPI_BUS_XFER_COMPLETE, NULL, NULL);
		if (ret == -ENOTSUP) {
			printf("mspi_register_callback not supported.\n");
		} else {
			zassert_equal(ret, 0, "mspi_register_callback failed.");
		}

		ret = mspi_get_channel_status(mspi_bus, 0);
		zassert_equal(ret, 0, "mspi_get_channel_status failed.");

		/* Identical fields do not make a different ID the configured device. */
		const struct mspi_dev_id other_id = dev_id[dev_idx];

		zassert_equal(mspi_dev_config(mspi_bus, &other_id, MSPI_DEVICE_CONFIG_NONE, NULL),
			      -ESTALE);

		/*
		 * Test controller reuse directly. Peripheral drivers request ALL
		 * when software-multiperipheral is enabled.
		 */
		ret = mspi_dev_config(mspi_bus, &dev_id[dev_idx], MSPI_DEVICE_CONFIG_NONE, NULL);
#if DT_NODE_HAS_COMPAT(MSPI_BUS_NODE, ambiq_mspi_controller)
		zassert_ok(ret);
		zassert_ok(mspi_get_channel_status(mspi_bus, 0));
#else
		zassert_equal(ret, -ESTALE);
#endif
	}
}

ZTEST_SUITE(mspi_api, NULL, NULL, NULL, NULL, NULL);
