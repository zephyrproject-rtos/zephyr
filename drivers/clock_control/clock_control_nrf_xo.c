/*
 * Copyright (c) 2016-2025 Nordic Semiconductor ASA
 * Copyright (c) 2016 Vinayak Kariappa Chettimada
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <zephyr/sys/onoff.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/nrf_clock_control.h>
#include "nrf_clock_calibration.h"
#include <nrfx_clock_xo.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/irq.h>
#include "clock_control_nrf_common.h"

LOG_MODULE_REGISTER(clock_control_xo, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define DT_DRV_COMPAT nordic_nrf_clock_xo

#define CLOCK_DEVICE_XO DEVICE_DT_GET_ONE(nordic_nrf_clock_xo)

/* Used only by HF clock */
#define XO_USER_BT      BIT(0)
#define XO_USER_GENERIC BIT(1)

/* This is an extension to enum clock_control_status */
#define CLOCK_CONTROL_STATUS_STARTED (CLOCK_CONTROL_STATUS_UNKNOWN + 1)

typedef struct {
	common_clock_data_t data;
#if CONFIG_CLOCK_CONTROL_NRF_ONOFF
	struct onoff_manager mgr_started;
	onoff_notify_fn notify_started;
	uint8_t active_managers;
#endif
} xo_clock_data_t;

static atomic_t xo_users;

#ifdef CONFIG_CLOCK_CONTROL_NRF_HFINT_CALIBRATION

static void nrf54l_errata_30_workaround(void)
{
	while (FIELD_GET(CLOCK_XO_STAT_STATE_Msk, NRF_CLOCK->XO.STAT) !=
	       CLOCK_XO_STAT_STATE_Running) {
	}
	const uint32_t higher_bits = *((volatile uint32_t *)0x50120820UL) & 0xFFFFFFC0;
	*((volatile uint32_t *)0x50120864UL) = 1 | BIT(31);
	*((volatile uint32_t *)0x50120848UL) = 1;
	uint32_t off_abs = 24;

	while (off_abs >= 24) {
		*((volatile uint32_t *)0x50120844UL) = 1;
		while (((*((volatile uint32_t *)0x50120840UL)) & (1 << 16)) != 0) {
		}
		const uint32_t current_cal = *((volatile uint32_t *)0x50120820UL) & 0x3F;
		const uint32_t cal_result = *((volatile uint32_t *)0x50120840UL) & 0x7FF;
		int32_t off = 1024 - cal_result;

		off_abs = (off < 0) ? -off : off;

		if (off >= 24 && current_cal < 0x3F) {
			*((volatile uint32_t *)0x50120820UL) = higher_bits | (current_cal + 1);
		} else if (off <= -24 && current_cal > 0) {
			*((volatile uint32_t *)0x50120820UL) = higher_bits | (current_cal - 1);
		}
	}

	*((volatile uint32_t *)0x50120848UL) = 0;
	*((volatile uint32_t *)0x50120864UL) = 0;
}

#endif

void clk_started_event_handle(const struct device *dev)
{
	if (((xo_clock_data_t *)dev->data)->notify_started != NULL) {
		((xo_clock_data_t *)dev->data)
			->notify_started(&((xo_clock_data_t *)dev->data)->mgr_started, 0);
		((xo_clock_data_t *)dev->data)->notify_started = NULL;
	}
}

static void clk_ready_event_handle(const struct device *dev)
{
#if CONFIG_CLOCK_CONTROL_NRF_HFINT_CALIBRATION
	if (NRF_ERRATA_DYNAMIC_CHECK(54L, 30)) {
		nrf54l_errata_30_workaround();
	}
#endif
	common_clk_ready_handle(dev);
}

static void generic_xo_start(void)
{
	bool clk_ready = false;
	bool clk_started = false;
	bool start = true;

	unsigned int key = irq_lock();

	if (atomic_or(&xo_users, XO_USER_GENERIC) & XO_USER_BT) {

		start = false;

		switch (common_get_state(CLOCK_DEVICE_XO)) {
		case CLOCK_CONTROL_STATUS_ON:
			clk_ready = true;
		case CLOCK_CONTROL_STATUS_STARTED:
			clk_started = true;
			break;
		default:
			break;
		}
	}

	irq_unlock(key);

	if (start) {
		nrfx_clock_xo_start();
	}

	if (clk_started) {
		/* Clock already started by z_nrf_clock_bt_ctlr_hf_request */
		clk_started_event_handle(CLOCK_DEVICE_XO);
	}

	if (clk_ready) {
		/* Clock already started by z_nrf_clock_bt_ctlr_hf_request */
		clk_ready_event_handle(CLOCK_DEVICE_XO);
	}
}

static void generic_xo_stop(void)
{
	/* It's not enough to use only atomic_and() here for synchronization,
	 * as the thread could be preempted right after that function but
	 * before nrfx_clock_xo_stop() is called and the preempting code could request
	 * the XO again. Then, the XO would be stopped inappropriately
	 * and xo_user would be left with an incorrect value.
	 */
	unsigned int key = irq_lock();

	xo_users &= ~XO_USER_GENERIC;
	/* Skip stopping if BT is still requesting the clock. */
	if (!(xo_users & XO_USER_BT)) {
		nrfx_clock_xo_stop();
	}

	irq_unlock(key);
}

static inline void set_started_state(const struct device *dev)
{
	atomic_set(&((common_clock_data_t *)dev->data)->state, CLOCK_CONTROL_STATUS_STARTED);
}

static void clock_event_handler(nrfx_clock_xo_event_type_t event)
{
	void (*handler)(const struct device *dev) = NULL;
	unsigned int key = irq_lock();

	if (common_get_state(CLOCK_DEVICE_XO) == CLOCK_CONTROL_STATUS_OFF) {
		irq_unlock(key);
		return;
	}

	switch (event) {
#if NRF_CLOCK_HAS_XO_TUNE
	case NRFX_CLOCK_XO_EVT_XO_TUNED:
		common_set_on_state(CLOCK_DEVICE_XO);
		handler = &clk_ready_event_handle;
		break;
	case NRFX_CLOCK_XO_EVT_HFCLK_STARTED:
		set_started_state(CLOCK_DEVICE_XO);
		handler = &clk_started_event_handle;
		break;
	case NRFX_CLOCK_XO_EVT_XO_TUNE_ERROR:
	case NRFX_CLOCK_XO_EVT_XO_TUNE_FAILED:
		/* No processing needed */
		break;
#else
	/* HFCLK started should be used only if tune operation is done implicitly. */
	case NRFX_CLOCK_XO_EVT_HFCLK_STARTED:
		common_set_on_state(CLOCK_DEVICE_XO);
		handler = &clk_ready_event_handle;
		break;
#endif

#if NRF_CLOCK_HAS_PLL
	case NRFX_CLOCK_XO_EVT_PLL_STARTED:
		/* No processing needed. */
		break;
#endif
	}

	if (atomic_get(&xo_users) == 0) {
		common_set_off_state(CLOCK_DEVICE_XO);
	}

	if (!(atomic_get(&xo_users) & XO_USER_GENERIC)) {
		handler = NULL;
	}

	irq_unlock(key);

	if (handler != NULL) {
		handler(CLOCK_DEVICE_XO);
	}
}

void z_nrf_clock_bt_ctlr_hf_request(void)
{
	if (atomic_or(&xo_users, XO_USER_BT) & XO_USER_GENERIC) {
		/* generic request already activated clock. */
		return;
	}

	if(common_set_starting_state(CLOCK_DEVICE_XO) == 0) {
		nrfx_clock_xo_start();
	}
}

void z_nrf_clock_bt_ctlr_hf_release(void)
{
	/* It's not enough to use only atomic_and() here for synchronization,
	 * see the explanation in generic_hfclk_stop().
	 */
	unsigned int key = irq_lock();

	xo_users &= ~XO_USER_BT;
	/* Skip stopping if generic is still requesting the clock. */
	if (!(xo_users & XO_USER_GENERIC)) {
		common_set_off_state(CLOCK_DEVICE_XO);
		nrfx_clock_xo_stop();
	}

	irq_unlock(key);
}

#if DT_NODE_EXISTS(DT_NODELABEL(hfxo))
uint32_t z_nrf_clock_bt_ctlr_hf_get_startup_time_us(void)
{
	return DT_PROP(DT_NODELABEL(hfxo), startup_time_us);
}
#endif

#if CONFIG_CLOCK_CONTROL_NRF_ONOFF

static struct onoff_manager *get_manager_from_spec(const struct nrf_clock_spec *spec)
{
	if (spec == NULL || spec->precision == NRF_CLOCK_CONTROL_PRECISION_HIGH) {
		return &((common_clock_data_t *)CLOCK_DEVICE_XO->data)->mgr;
	} else {
		return &((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->mgr_started;
	}
}

static bool manager_is_high_precision(struct onoff_manager *mgr)
{
	return mgr == &((common_clock_data_t *)CLOCK_DEVICE_XO->data)->mgr;
}

static int merge_clock_and_onoff_states(int reported_state, const struct nrf_clock_spec *spec)
{
	/* merged states result table
	 * columns - secondary_state
	 * rows - reported_state
	 *          |  OFF   |  TO_ON  |   ON    | TO_OFF
	 *   OFF    |  off   |clk_based|clk_based| to_off
	 *   TO_ON  | to_on  |  to_on  | to_on   | to_on
	 *   ON     |   on   |    on   |   on    | on
	 *   TO_OFF | to_off |clk_based|clk_based| to_off
	 */

	if (reported_state < 0) {
		return reported_state;
	}

	unsigned int key = irq_lock();

	int secondary_state;
	int clock_based_state;
	uint32_t clk_state = common_get_state(CLOCK_DEVICE_XO);
	bool high_precision =
		(spec == NULL) || (spec->precision == NRF_CLOCK_CONTROL_PRECISION_HIGH);
	if (high_precision) {
		secondary_state = ((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->mgr_started.flags &
				  ONOFF_STATE_MASK;
	} else {
		secondary_state = ((common_clock_data_t *)CLOCK_DEVICE_XO->data)->mgr.flags &
				  ONOFF_STATE_MASK;
	}

	irq_unlock(key);

	switch (clk_state) {
	case CLOCK_CONTROL_STATUS_OFF:
		clock_based_state = ONOFF_STATE_OFF;
		break;
	case CLOCK_CONTROL_STATUS_STARTING:
		clock_based_state = ONOFF_STATE_TO_ON;
		break;
	case CLOCK_CONTROL_STATUS_STARTED:
		if (high_precision) {
			clock_based_state = ONOFF_STATE_TO_ON;
		} else {
			clock_based_state = ONOFF_STATE_ON;
		}
		break;
	case CLOCK_CONTROL_STATUS_ON:
		clock_based_state = ONOFF_STATE_ON;
		break;
	default:
		clock_based_state = ONOFF_STATE_OFF;
		break;
	}

	if (reported_state == ONOFF_STATE_OFF) {
		if ((secondary_state == ONOFF_STATE_ON) || (secondary_state == ONOFF_STATE_TO_ON)) {
			return clock_based_state;
		} else {
			return secondary_state;
		}
	} else if (reported_state == ONOFF_STATE_TO_OFF) {
		if ((secondary_state == ONOFF_STATE_ON) || (secondary_state == ONOFF_STATE_TO_ON)) {
			return clock_based_state;
		} else {
			return ONOFF_STATE_TO_OFF;
		}
	}

	return reported_state;
}

static int api_request(const struct device *dev, const struct nrf_clock_spec *spec,
		       struct onoff_client *cli)
{
	return merge_clock_and_onoff_states(onoff_request(get_manager_from_spec(spec), cli), spec);
}

static int api_release(const struct device *dev, const struct nrf_clock_spec *spec)
{
	return merge_clock_and_onoff_states(onoff_release(get_manager_from_spec(spec)), spec);
}

static int api_cancel_or_release(const struct device *dev, const struct nrf_clock_spec *spec,
				 struct onoff_client *cli)
{
	return merge_clock_and_onoff_states(
		onoff_cancel_or_release(get_manager_from_spec(spec), cli), spec);
}

static void onoff_start(struct onoff_manager *manager, onoff_notify_fn notify)
{
	bool start = false;
	bool call = false;
	uint32_t state;
	int res;

	unsigned int key = irq_lock();

	state = common_get_state(CLOCK_DEVICE_XO);

	if (((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->active_managers == 0) {
		res = common_set_starting_state(CLOCK_DEVICE_XO);
		
		if(res != 0) {
			notify(manager, res);
			irq_unlock(key);
			return;
		}
		
		start = true;
		((common_clock_data_t *)CLOCK_DEVICE_XO->data)->api_call = false;
	} else {
		call = (state == CLOCK_CONTROL_STATUS_ON) ||
		       ((state == CLOCK_CONTROL_STATUS_STARTED) &&
			!manager_is_high_precision(manager));
	}

	if (!call) {
		if (manager_is_high_precision(manager)) {
			((common_clock_data_t *)CLOCK_DEVICE_XO->data)->user_data = notify;
			((common_clock_data_t *)CLOCK_DEVICE_XO->data)->cb =
				common_onoff_ready_callback;
		} else {
			((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->notify_started = notify;
		}
	}

	((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->active_managers++;

	irq_unlock(key);

	if (start) {
		((common_clock_config_t *)CLOCK_DEVICE_XO->config)->start();
	}

	if (call) {
		notify(manager, 0);
	}
}

static void onoff_stop(struct onoff_manager *manager, onoff_notify_fn notify)
{
	bool stop = false;
	int res = 0;

	unsigned int key = irq_lock();

	__ASSERT_NO_MSG(((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->active_managers > 0);

	((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->active_managers--;
	if (((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->active_managers == 0) {
		stop = true;
	}

	irq_unlock(key);

	if (stop) {
		res = common_stop(CLOCK_DEVICE_XO, false);
	}

	notify(manager, res);
}

#ifdef CONFIG_CLOCK_CONTROL_NRF_HFINT_CALIBRATION
#if CONFIG_CLOCK_CONTROL_NRF_HFINT_CALIBRATION_PERIOD

static struct onoff_client hf_cal_cli;

static void calibration_finished_callback(struct onoff_manager *mgr, struct onoff_client *cli,
					  uint32_t state, int res)
{
	(void)api_cancel_or_release(CLOCK_DEVICE_XO, NULL, cli);
}

static void calibration_handler(struct k_timer *timer)
{
	nrf_clock_hfclk_t clk_src;

	bool ret = nrfx_clock_xo_running_check(&clk_src);

	if (ret && (clk_src == NRF_CLOCK_HFCLK_HIGH_ACCURACY)) {
		return;
	}

	sys_notify_init_callback(&hf_cal_cli.notify, calibration_finished_callback);
	api_request(CLOCK_DEVICE_XO, NULL, &hf_cal_cli);
}

static K_TIMER_DEFINE(calibration_timer, calibration_handler, NULL);

static int calibration_init(void)
{
	k_timer_start(&calibration_timer, K_NO_WAIT,
		      K_MSEC(CONFIG_CLOCK_CONTROL_NRF_HFINT_CALIBRATION_PERIOD));

	return 0;
}

SYS_INIT(calibration_init, APPLICATION, 0);

#endif /* CONFIG_CLOCK_CONTROL_NRF_HFINT_CALIBRATION_PERIOD */
#endif /* CONFIG_CLOCK_CONTROL_NRF_HFINT_CALIBRATION */
#endif /* CONFIG_CLOCK_CONTROL_NRF_ONOFF */

static int clk_init(const struct device *dev)
{
#if CONFIG_CLOCK_CONTROL_NRF_ONOFF
	int err;
	static const struct onoff_transitions transitions = {.start = onoff_start,
							     .stop = onoff_stop};
#endif

	if (nrfx_clock_xo_init(clock_event_handler) != 0) {
		return -EIO;
	}

	((common_clock_data_t *)dev->data)->dev = dev;

	common_connect_irq();
#if CONFIG_CLOCK_CONTROL_NRF_ONOFF
	err = onoff_manager_init(&((common_clock_data_t *)CLOCK_DEVICE_XO->data)->mgr,
				 &transitions);
	if (err < 0) {
		return err;
	}

	err = onoff_manager_init(&((xo_clock_data_t *)CLOCK_DEVICE_XO->data)->mgr_started,
				 &transitions);
	if (err < 0) {
		return err;
	}
#endif

	common_set_off_state(dev);

	return 0;
}

CLOCK_CONTROL_NRF_IRQ_HANDLERS_ITERABLE(clock_control_nrf_xo, &nrfx_clock_xo_irq_handler);

DEVICE_API(nrf_clock_control, xo_clock_control_api) = {
	.std_api = {
		.on = common_api_blocking_start,
		.off = common_api_stop,
		.async_on = common_api_start,
		.get_status = common_api_get_status,
	},
#if CONFIG_CLOCK_CONTROL_NRF_ONOFF
	.request = api_request,
	.release = api_release,
	.cancel_or_release = api_cancel_or_release,
#endif
};

static xo_clock_data_t data;

static const common_clock_config_t config = {
	.start = generic_xo_start,
	.stop = generic_xo_stop,
};

DEVICE_DT_DEFINE(DT_COMPAT_GET_ANY_STATUS_OKAY(nordic_nrf_clock_xo), clk_init, NULL, &data, &config,
		 PRE_KERNEL_1, CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &xo_clock_control_api);
