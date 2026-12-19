/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_mspm0_fcc

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/clock_monitor.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/clock-monitor/mspm0-fcc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <soc_sysctl.h>

#include "clock_monitor_common.h"

LOG_MODULE_REGISTER(clock_monitor_mspm0_fcc, CONFIG_CLOCK_MONITOR_LOG_LEVEL);

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "only one FCC instance is supported");

/* Trigger (reference) clock that defines the measurement window. */
#define FCC_REF_CLK MSPM0_CLOCK_LFCLK

#define FCC_MAX_PERIODS 32U
#define FCC_TARGET_MAX  7U
/* Additional 1-tick polls after the window before declaring the clock lost. */
#define FCC_EXTRA_POLLS 4U

enum mspm0_fcc_state {
	FCC_STATE_IDLE = 0,
	FCC_STATE_CONFIGURING,
	FCC_STATE_CONFIGURED,
	FCC_STATE_RUNNING,
};

struct mspm0_fcc_config {
	const struct device *sysctl;
	const struct pinctrl_dev_config *pincfg;
	uint8_t default_target;
};

struct mspm0_fcc_data {
	struct k_spinlock lock;
	struct k_timer timer;
	enum mspm0_fcc_state state;
	clock_monitor_callback_t cb;
	void *user_data;
	uint32_t trig_hz; /* reference rate */
	uint32_t periods; /* window length in reference clock cycles */
	uint8_t target;   /* FCCSELCLK value */
	uint8_t polls_left;
	uint32_t last_rate_hz;
	bool has_rate;
	bool clock_lost;
};

/* clock controller providing the reference clock rate */
static const struct device *const ckm = DEVICE_DT_GET(DT_NODELABEL(ckm));

static void mspm0_fcc_complete(const struct device *dev, bool timed_out)
{
	const struct mspm0_fcc_config *config = dev->config;
	struct mspm0_fcc_data *data = dev->data;
	struct clock_monitor_event_data evt = {0};
	clock_monitor_callback_t cb;
	void *user_data;
	uint32_t count = 0U;
	k_spinlock_key_t key;

	if (!timed_out && syscon_read_reg(config->sysctl, SYSCTL_FCC_OFFSET, &count) != 0) {
		timed_out = true;
	}
	count &= SYSCTL_FCC_DATA;

	key = k_spin_lock(&data->lock);
	if (data->state != FCC_STATE_RUNNING) {
		/* stop() or a new configure() won the race. */
		k_spin_unlock(&data->lock, key);
		return;
	}

	if (timed_out || count == 0U) {
		data->clock_lost = true;
		evt.events = CLOCK_MONITOR_EVT_CLOCK_LOST;
	} else {
		evt.measured_hz =
			(uint32_t)(((uint64_t)count * data->trig_hz + (data->periods / 2U)) /
				   data->periods);
		evt.events = CLOCK_MONITOR_EVT_MEASURE_DONE;
		data->last_rate_hz = evt.measured_hz;
		data->has_rate = true;
		data->clock_lost = false;
	}

	/* return to the configured state before the callback so it can restart. */
	data->state = FCC_STATE_CONFIGURED;
	cb = data->cb;
	user_data = data->user_data;
	k_spin_unlock(&data->lock, key);

	if (cb != NULL) {
		cb(dev, &evt, user_data);
	}
}

static void mspm0_fcc_timer_handler(struct k_timer *timer)
{
	const struct device *dev = k_timer_user_data_get(timer);
	const struct mspm0_fcc_config *config = dev->config;
	struct mspm0_fcc_data *data = dev->data;
	uint32_t status;
	bool done;
	bool timed_out = false;

	if (syscon_read_reg(config->sysctl, SYSCTL_CLKSTATUS_OFFSET, &status) != 0) {
		status = 0U;
	}
	done = (status & SYSCTL_CLKSTATUS_FCCDONE) != 0U;

	if (!done) {
		if (data->polls_left > 0U) {
			data->polls_left--;
			return;
		}
		timed_out = true;
	}

	k_timer_stop(timer);
	mspm0_fcc_complete(dev, timed_out);
}

static int mspm0_fcc_configure(const struct device *dev, const struct clock_monitor_config *cfg)
{
	static const struct mspm0_sys_clock lfclk = {.clk = FCC_REF_CLK};
	struct mspm0_fcc_data *data = dev->data;
	enum mspm0_fcc_state prev_state;
	k_spinlock_key_t key;
	uint32_t trig_hz = 0U;
	uint32_t periods;
	int ret;

	if (cfg->mode != CLOCK_MONITOR_MODE_MEASURE) {
		return -ENOTSUP;
	}
	if (cfg->measure.window_ns == 0U) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	if (data->state == FCC_STATE_RUNNING || data->state == FCC_STATE_CONFIGURING) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	prev_state = data->state;
	data->state = FCC_STATE_CONFIGURING;
	k_spin_unlock(&data->lock, key);

	ret = clock_control_get_rate(ckm, (clock_control_subsys_t)&lfclk, &trig_hz);
	if (ret != 0 || trig_hz == 0U) {
		LOG_ERR("%s: reference clock rate unavailable (%d)", dev->name, ret);
		ret = -EIO;
		goto restore;
	}

	ret = clock_monitor_compute_ref_cnt(cfg->measure.window_ns, trig_hz, FCC_MAX_PERIODS,
					    &periods);
	if (ret != 0) {
		LOG_ERR("%s: window_ns=%u is not 1..%u periods of %u Hz", dev->name,
			cfg->measure.window_ns, FCC_MAX_PERIODS, trig_hz);
		ret = -EINVAL;
		goto restore;
	}

	key = k_spin_lock(&data->lock);
	data->cb = cfg->callback;
	data->user_data = cfg->user_data;
	data->trig_hz = trig_hz;
	data->periods = periods;
	data->last_rate_hz = 0U;
	data->has_rate = false;
	data->clock_lost = false;
	data->state = FCC_STATE_CONFIGURED;
	k_spin_unlock(&data->lock, key);
	return 0;

restore:
	key = k_spin_lock(&data->lock);
	data->state = prev_state;
	k_spin_unlock(&data->lock, key);
	return ret;
}

static int mspm0_fcc_start(const struct device *dev)
{
	const struct mspm0_fcc_config *config = dev->config;
	struct mspm0_fcc_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t window_ns;
	uint32_t mask;
	uint32_t val;
	int ret;

	key = k_spin_lock(&data->lock);
	if (data->state == FCC_STATE_RUNNING || data->state == FCC_STATE_CONFIGURING) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	if (data->state != FCC_STATE_CONFIGURED) {
		k_spin_unlock(&data->lock, key);
		return -EINVAL;
	}

	/* rise-to-rise trigger, FCCTRIGCNT = periods - 1. */
	mask = SYSCTL_GENCLKCFG_FCCTRIGCNT | SYSCTL_GENCLKCFG_FCCLVLTRIG |
	       SYSCTL_GENCLKCFG_FCCTRIGSRC | SYSCTL_GENCLKCFG_FCCSELCLK;
	val = FIELD_PREP(SYSCTL_GENCLKCFG_FCCTRIGCNT, data->periods - 1U) |
	      FIELD_PREP(SYSCTL_GENCLKCFG_FCCTRIGSRC, SYSCTL_GENCLKCFG_FCCTRIGSRC_VAL_LFCLK) |
	      FIELD_PREP(SYSCTL_GENCLKCFG_FCCSELCLK, data->target);

	ret = syscon_update_bits(config->sysctl, SYSCTL_GENCLKCFG_OFFSET, mask, val);
	if (ret == 0) {
		ret = syscon_write_reg(config->sysctl, SYSCTL_FCCCMD_OFFSET,
				       SYSCTL_FCCCMD_KEY | SYSCTL_FCCCMD_GO);
	}
	if (ret != 0) {
		k_spin_unlock(&data->lock, key);
		return -EIO;
	}

	data->state = FCC_STATE_RUNNING;
	data->polls_left = FCC_EXTRA_POLLS;
	window_ns = ((uint64_t)data->periods * NSEC_PER_SEC) / data->trig_hz;
	k_timer_start(&data->timer, K_NSEC(window_ns), K_TICKS(1));
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int mspm0_fcc_stop(const struct device *dev)
{
	struct mspm0_fcc_data *data = dev->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);
	k_timer_stop(&data->timer);
	if (data->state == FCC_STATE_RUNNING) {
		data->state = FCC_STATE_CONFIGURED;
	}
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int mspm0_fcc_get_rate(const struct device *dev, uint32_t *rate_hz)
{
	struct mspm0_fcc_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	key = k_spin_lock(&data->lock);
	if (data->clock_lost) {
		ret = -EIO;
	} else if (data->has_rate) {
		*rate_hz = data->last_rate_hz;
		ret = 0;
	} else {
		ret = -EAGAIN;
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int mspm0_fcc_set_source(const struct device *dev, uint32_t reference, uint32_t target)
{
	struct mspm0_fcc_data *data = dev->data;
	bool ref_req = (reference != MSPM0_FCC_SOURCE_UNCHANGED);
	bool tar_req = (target != MSPM0_FCC_SOURCE_UNCHANGED);
	k_spinlock_key_t key;

	if (!ref_req && !tar_req) {
		return -EINVAL;
	}
	/* LFCLK is the only supported trigger clock. */
	if ((ref_req && reference != MSPM0_FCC_REF_LFCLK) || (tar_req && target > FCC_TARGET_MAX)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	if (data->state == FCC_STATE_RUNNING || data->state == FCC_STATE_CONFIGURING) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	/* configure new target */
	if (tar_req && data->target != target) {
		data->target = (uint8_t)target;
		data->has_rate = false;
		data->clock_lost = false;
	}

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int mspm0_fcc_init(const struct device *dev)
{
	const struct mspm0_fcc_config *config = dev->config;
	struct mspm0_fcc_data *data = dev->data;
	int ret;

	if (!device_is_ready(config->sysctl) || !device_is_ready(ckm)) {
		return -ENODEV;
	}

	if (config->pincfg != NULL) {
		ret = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
		if (ret != 0) {
			return ret;
		}
	}

	data->state = FCC_STATE_IDLE;
	data->target = config->default_target;
	k_timer_init(&data->timer, mspm0_fcc_timer_handler, NULL);
	k_timer_user_data_set(&data->timer, (void *)dev);

	return 0;
}

static DEVICE_API(clock_monitor, mspm0_fcc_api) = {
	.configure = mspm0_fcc_configure,
	.start = mspm0_fcc_start,
	.stop = mspm0_fcc_stop,
	.get_rate = mspm0_fcc_get_rate,
	.set_source = mspm0_fcc_set_source,
};

BUILD_ASSERT(DT_INST_PROP(0, ti_target_clock) <= FCC_TARGET_MAX,
	     "ti,mspm0-fcc ti,target-clock out of range");

#if DT_INST_NODE_HAS_PROP(0, pinctrl_0)
PINCTRL_DT_INST_DEFINE(0);
#endif

static struct mspm0_fcc_data mspm0_fcc_dev_data;
static const struct mspm0_fcc_config mspm0_fcc_cfg = {
	.sysctl = DEVICE_DT_GET(DT_NODELABEL(sysctl)),
	.pincfg = COND_CODE_1(DT_INST_NODE_HAS_PROP(0, pinctrl_0),
			      (PINCTRL_DT_INST_DEV_CONFIG_GET(0)), (NULL)),
	.default_target = DT_INST_PROP(0, ti_target_clock),
};

DEVICE_DT_INST_DEFINE(0, mspm0_fcc_init, NULL, &mspm0_fcc_dev_data, &mspm0_fcc_cfg, POST_KERNEL,
		      CONFIG_CLOCK_MONITOR_INIT_PRIORITY, &mspm0_fcc_api);
