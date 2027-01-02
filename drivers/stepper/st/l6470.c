/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Frédéric Mahiant
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * ST L6470 parent device: SPI transport, reset and chip configuration,
 * FLAG/BUSY handling. The chip is either alone on a chip select, or a member
 * of a daisy chain (l6470_chain.c). Motion and power-stage APIs live in the
 * children (l6470_stepper_ctrl.c, l6470_stepper_driver.c).
 */

#define DT_DRV_COMPAT st_l6470

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#include "l6470.h"
#include "l6470_reg.h"

LOG_MODULE_REGISTER(l6470, CONFIG_STEPPER_LOG_LEVEL);

/* A register value from devicetree, written at init */
struct l6470_reg_init {
	uint8_t reg;
	uint16_t value;
};

struct l6470_config {
	/* Own bus and chip select, unused by a daisy chain member */
	struct spi_dt_spec spi;
	/* Daisy chain and position in it, NULL for a chip on its own */
	const struct device *chain;
	uint8_t position;
	struct gpio_dt_spec stby_rst_gpio;
	struct gpio_dt_spec flag_gpio;
	struct gpio_dt_spec busy_gpio;
	/* CONFIG register, written first (clock source) */
	uint16_t config;
	/* Other chip-level registers, written after CONFIG */
	const struct l6470_reg_init *params;
	size_t num_params;
	const struct device *stepper_driver;
	const struct device *motion_controller;
};

/*
 * EXT_CLK:OSC_SEL code (CONFIG bits 3:0, Table 23) of the "clock-source" enum
 * entry at index idx, in binding order:
 *   0      internal                        -> 0x0
 *   1..4   internal-oscout-2/4/8/16mhz     -> 0x8..0xB
 *   5..8   crystal-8/16/24/32mhz           -> 0x4..0x7
 *   9..12  ext-clock-8/16/24/32mhz         -> 0xC..0xF
 */
#define L6470_CLOCK_SOURCE_CODE(idx)                                                               \
	(((idx) == 0)   ? 0x0                                                                      \
	 : ((idx) <= 4) ? (0x8 + (idx) - 1)                                                        \
	 : ((idx) <= 8) ? (0x4 + (idx) - 5)                                                        \
			: (0xC + (idx) - 9))

/* OSC_SEL[2] set: crystal or external clock on OSCIN */
#define L6470_OSC_SEL_EXTERNAL BIT(2)

/* Internal to external oscillator switching delay t_extosc = 3 ms (Table 5) */
#define L6470_T_EXTOSC_MS 3

#define L6470_POLL_INTERVAL K_MSEC(CONFIG_STEPPER_ST_L6470_POLL_INTERVAL_MS)

struct l6470_data {
	/* Serialises multi-byte commands: CS toggles between bytes */
	struct k_mutex lock;
	/* GetStatus and event dispatch, run on a GPIO interrupt or periodically */
	struct k_work_delayable status_work;
	/* Without busy-gpios: poll until the command in progress releases BUSY */
	atomic_t motion_poll;
	struct gpio_callback flag_cb;
	struct gpio_callback busy_cb;
	const struct device *dev;
};

/* Number of bytes of each register, indexed by address (Table 9) */
static const uint8_t l6470_reg_len[L6470_REG_MAX + 1] = {
	[L6470_REG_ABS_POS] = 3,    [L6470_REG_EL_POS] = 2,    [L6470_REG_MARK] = 3,
	[L6470_REG_SPEED] = 3,      [L6470_REG_ACC] = 2,       [L6470_REG_DEC] = 2,
	[L6470_REG_MAX_SPEED] = 2,  [L6470_REG_MIN_SPEED] = 2, [L6470_REG_KVAL_HOLD] = 1,
	[L6470_REG_KVAL_RUN] = 1,   [L6470_REG_KVAL_ACC] = 1,  [L6470_REG_KVAL_DEC] = 1,
	[L6470_REG_INT_SPEED] = 2,  [L6470_REG_ST_SLP] = 1,    [L6470_REG_FN_SLP_ACC] = 1,
	[L6470_REG_FN_SLP_DEC] = 1, [L6470_REG_K_THERM] = 1,   [L6470_REG_ADC_OUT] = 1,
	[L6470_REG_OCD_TH] = 1,     [L6470_REG_STALL_TH] = 1,  [L6470_REG_FS_SPD] = 2,
	[L6470_REG_STEP_MODE] = 1,  [L6470_REG_ALARM_EN] = 1,  [L6470_REG_CONFIG] = 2,
	[L6470_REG_STATUS] = 2,
};

/* One byte per CS cycle; returns the byte shifted out by the chip */
static int l6470_xfer_byte(const struct device *dev, uint8_t tx, uint8_t *rx)
{
	const struct l6470_config *config = dev->config;
	uint8_t rx_byte = 0;

	if (IS_ENABLED(CONFIG_STEPPER_ST_L6470_DAISY_CHAIN) && config->chain != NULL) {
		return l6470_chain_xfer_byte(config->chain, config->position, tx, rx);
	}

	const struct spi_buf tx_buf = {.buf = &tx, .len = 1};
	const struct spi_buf rx_buf = {.buf = &rx_byte, .len = 1};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
	int ret;

	ret = spi_transceive_dt(&config->spi, &tx_set, &rx_set);
	k_busy_wait(L6470_T_DISCS_US);
	if (rx != NULL) {
		*rx = rx_byte;
	}

	return ret;
}

/* Serialises multi-byte commands, across the whole chain if there is one */
static struct k_mutex *l6470_bus_lock(const struct device *dev)
{
	const struct l6470_config *config = dev->config;
	struct l6470_data *data = dev->data;

	if (IS_ENABLED(CONFIG_STEPPER_ST_L6470_DAISY_CHAIN) && config->chain != NULL) {
		return l6470_chain_lock(config->chain);
	}

	return &data->lock;
}

/* Send cmd + tx_len argument bytes, or cmd + rx_len NOPs collecting the answer */
static int l6470_transaction(const struct device *dev, uint8_t cmd, uint32_t arg, uint8_t tx_len,
			     uint32_t *answer, uint8_t rx_len)
{
	struct k_mutex *lock = l6470_bus_lock(dev);
	uint32_t value = 0;
	uint8_t rx;
	int ret;

	k_mutex_lock(lock, K_FOREVER);

	ret = l6470_xfer_byte(dev, cmd, NULL);
	for (int i = tx_len - 1; ret == 0 && i >= 0; i--) {
		ret = l6470_xfer_byte(dev, (arg >> (8 * i)) & 0xFF, NULL);
	}
	for (int i = 0; ret == 0 && i < rx_len; i++) {
		ret = l6470_xfer_byte(dev, L6470_CMD_NOP, &rx);
		value = (value << 8) | rx;
	}

	k_mutex_unlock(lock);

	if (ret != 0) {
		LOG_ERR("%s: SPI error %d on command 0x%02x", dev->name, ret, cmd);
		return ret;
	}
	if (answer != NULL) {
		*answer = value;
	}

	return 0;
}

int l6470_send(const struct device *dev, uint8_t cmd, uint32_t arg, uint8_t arg_len)
{
	if (arg_len > 3) {
		return -EINVAL;
	}

	return l6470_transaction(dev, cmd, arg, arg_len, NULL, 0);
}

int l6470_set_param(const struct device *dev, uint8_t reg, uint32_t value)
{
	if (reg == 0 || reg > L6470_REG_MAX) {
		return -EINVAL;
	}

	return l6470_transaction(dev, L6470_CMD_SET_PARAM | reg, value, l6470_reg_len[reg], NULL,
				 0);
}

int l6470_get_param(const struct device *dev, uint8_t reg, uint32_t *value)
{
	if (reg == 0 || reg > L6470_REG_MAX) {
		return -EINVAL;
	}

	return l6470_transaction(dev, L6470_CMD_GET_PARAM | reg, 0, 0, value, l6470_reg_len[reg]);
}

int l6470_get_status(const struct device *dev, uint16_t *status)
{
	uint32_t value;
	int ret;

	ret = l6470_transaction(dev, L6470_CMD_GET_STATUS, 0, 0, &value, 2);
	if (ret == 0) {
		*status = (uint16_t)value;
	}

	return ret;
}

/*
 * Without FLAG, faults and stalls can only be seen by reading STATUS, and they
 * can happen at standstill too (holding torque): poll all the time.
 */
static bool l6470_poll_continuously(const struct device *dev)
{
	const struct l6470_config *config = dev->config;

	return config->flag_gpio.port == NULL;
}

void l6470_poll_motion(const struct device *dev)
{
	const struct l6470_config *config = dev->config;
	struct l6470_data *data = dev->data;

	/* With BUSY wired, its release interrupt reports the end of the command */
	if (config->busy_gpio.port != NULL) {
		return;
	}

	atomic_set(&data->motion_poll, 1);
	/* Keeps an earlier poll if one is already scheduled */
	k_work_schedule(&data->status_work, L6470_POLL_INTERVAL);
}

static void l6470_status_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct l6470_data *data = CONTAINER_OF(dwork, struct l6470_data, status_work);
	const struct device *dev = data->dev;
	const struct l6470_config *config = dev->config;
	uint16_t status;

	if (l6470_get_status(dev, &status) != 0) {
		/* Transient bus error: try again at the next period */
		goto reschedule;
	}

	LOG_DBG("%s: STATUS 0x%04x", dev->name, status);

	/* BUSY (active low) released: the motion command being polled is over */
	if ((status & L6470_STATUS_BUSY) != 0) {
		atomic_clear(&data->motion_poll);
	}

	/* Children may not be initialised yet when the first poll runs */
	if (IS_ENABLED(CONFIG_STEPPER_ST_L6470_STEPPER_DRIVER) && config->stepper_driver != NULL &&
	    device_is_ready(config->stepper_driver)) {
		l6470_stepper_driver_handle_status(config->stepper_driver, status);
	}
	if (IS_ENABLED(CONFIG_STEPPER_ST_L6470_STEPPER_CTRL) && config->motion_controller != NULL &&
	    device_is_ready(config->motion_controller)) {
		l6470_stepper_ctrl_handle_status(config->motion_controller, status);
	}

reschedule:
	if (l6470_poll_continuously(dev) || atomic_get(&data->motion_poll) != 0) {
		k_work_schedule(dwork, L6470_POLL_INTERVAL);
	}
}

/* SPI cannot be used from ISR context: GPIO callbacks defer GetStatus to the work queue */
static void l6470_flag_cb(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	struct l6470_data *data = CONTAINER_OF(cb, struct l6470_data, flag_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);
	k_work_reschedule(&data->status_work, K_NO_WAIT);
}

static void l6470_busy_cb(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	struct l6470_data *data = CONTAINER_OF(cb, struct l6470_data, busy_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);
	k_work_reschedule(&data->status_work, K_NO_WAIT);
}

static int l6470_gpio_irq_init(const struct gpio_dt_spec *spec, struct gpio_callback *cb,
			       gpio_callback_handler_t handler, gpio_flags_t edge)
{
	int ret;

	if (spec->port == NULL) {
		return 0;
	}
	if (!gpio_is_ready_dt(spec)) {
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(spec, GPIO_INPUT);
	if (ret != 0) {
		return ret;
	}

	gpio_init_callback(cb, handler, BIT(spec->pin));
	ret = gpio_add_callback_dt(spec, cb);
	if (ret != 0) {
		return ret;
	}

	return gpio_pin_interrupt_configure_dt(spec, edge);
}

static int l6470_reset(const struct device *dev)
{
	const struct l6470_config *config = dev->config;
	int ret;

	if (config->stby_rst_gpio.port != NULL) {
		/* Hardware reset: hold STBY/RST active for at least t_STBY,min = 10 us */
		ret = gpio_pin_set_dt(&config->stby_rst_gpio, 1);
		if (ret != 0) {
			return ret;
		}
		k_busy_wait(10);
		ret = gpio_pin_set_dt(&config->stby_rst_gpio, 0);
	} else {
		ret = l6470_cmd(dev, L6470_CMD_RESET_DEVICE);
	}
	if (ret != 0) {
		return ret;
	}

	/* Logic (t_logicwu = 45 us) and charge pump (t_cpwu = 650 us) wake-up */
	k_sleep(K_MSEC(1));

	return 0;
}

/*
 * Write the devicetree configuration. Must run right after a reset:
 * the clock source may only change after a hardware reset (§6.8), and the
 * WH/WS registers need the bridges in HiZ and the motor stopped, as at reset.
 */
static int l6470_configure(const struct device *dev)
{
	const struct l6470_config *config = dev->config;
	uint32_t readback;
	int ret;

	ret = l6470_set_param(dev, L6470_REG_CONFIG, config->config);
	if (ret != 0) {
		return ret;
	}

	if ((config->config & L6470_CONFIG_OSC_SEL & L6470_OSC_SEL_EXTERNAL) != 0) {
		k_sleep(K_MSEC(L6470_T_EXTOSC_MS));
	}

	/* A chip left without clock (missing crystal or OSCIN signal) stops answering */
	ret = l6470_get_param(dev, L6470_REG_CONFIG, &readback);
	if (ret != 0) {
		return ret;
	}
	if (readback != config->config) {
		LOG_ERR("%s: CONFIG reads 0x%04x instead of 0x%04x, check the clock source",
			dev->name, readback, config->config);
		return -EIO;
	}

	for (size_t i = 0; i < config->num_params; i++) {
		ret = l6470_set_param(dev, config->params[i].reg, config->params[i].value);
		if (ret != 0) {
			LOG_ERR("%s: writing register 0x%02x failed (%d)", dev->name,
				config->params[i].reg, ret);
			return ret;
		}
	}

	return 0;
}

static int l6470_init(const struct device *dev)
{
	const struct l6470_config *config = dev->config;
	struct l6470_data *data = dev->data;
	uint32_t reg;
	uint16_t status;
	int ret;

	data->dev = dev;
	k_mutex_init(&data->lock);
	k_work_init_delayable(&data->status_work, l6470_status_work_handler);

	if (config->chain != NULL) {
		if (!device_is_ready(config->chain)) {
			LOG_ERR("%s: daisy chain not ready", dev->name);
			return -ENODEV;
		}
	} else if (!spi_is_ready_dt(&config->spi)) {
		LOG_ERR("%s: SPI bus not ready", dev->name);
		return -ENODEV;
	}

	if (config->stby_rst_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->stby_rst_gpio)) {
			return -ENODEV;
		}
		ret = gpio_pin_configure_dt(&config->stby_rst_gpio, GPIO_OUTPUT_INACTIVE);
		if (ret != 0) {
			return ret;
		}
	}

	/* A daisy chain resets all its chips itself */
	if (config->chain == NULL) {
		ret = l6470_reset(dev);
		if (ret != 0) {
			return ret;
		}
	}

	/* Probe: CONFIG reads back its reset value right after a reset */
	ret = l6470_get_param(dev, L6470_REG_CONFIG, &reg);
	if (ret != 0) {
		return ret;
	}
	if (reg != L6470_CONFIG_RESET_VALUE) {
		LOG_ERR("%s: unexpected CONFIG 0x%04x, no L6470 found", dev->name, reg);
		return -ENODEV;
	}

	ret = l6470_configure(dev);
	if (ret != 0) {
		return ret;
	}

	/* Clear the UVLO/reset flag latched at power-up */
	ret = l6470_get_status(dev, &status);
	if (ret != 0) {
		return ret;
	}

	ret = l6470_gpio_irq_init(&config->flag_gpio, &data->flag_cb, l6470_flag_cb,
				  GPIO_INT_EDGE_TO_ACTIVE);
	if (ret != 0) {
		LOG_ERR("%s: FLAG gpio init failed (%d)", dev->name, ret);
		return ret;
	}

	/* BUSY released (inactive) = command completed */
	ret = l6470_gpio_irq_init(&config->busy_gpio, &data->busy_cb, l6470_busy_cb,
				  GPIO_INT_EDGE_TO_INACTIVE);
	if (ret != 0) {
		LOG_ERR("%s: BUSY gpio init failed (%d)", dev->name, ret);
		return ret;
	}

	if (l6470_poll_continuously(dev)) {
		LOG_DBG("%s: no flag-gpios, polling STATUS every %d ms", dev->name,
			CONFIG_STEPPER_ST_L6470_POLL_INTERVAL_MS);
		k_work_schedule(&data->status_work, L6470_POLL_INTERVAL);
	}

	LOG_DBG("%s: initialised, STATUS 0x%04x", dev->name, status);

	return 0;
}

#define L6470_CONFIG_REG(inst)                                                                     \
	(L6470_CLOCK_SOURCE_CODE(DT_INST_ENUM_IDX(inst, clock_source)) |                           \
	 FIELD_PREP(L6470_CONFIG_SW_MODE, DT_INST_PROP(inst, sw_user_mode)) |                      \
	 FIELD_PREP(L6470_CONFIG_EN_VSCOMP, DT_INST_PROP(inst, en_vscomp)) |                       \
	 FIELD_PREP(L6470_CONFIG_OC_SD, !DT_INST_PROP(inst, no_oc_shutdown)) |                     \
	 FIELD_PREP(L6470_CONFIG_POW_SR, DT_INST_PROP(inst, pow_sr)) |                             \
	 FIELD_PREP(L6470_CONFIG_F_PWM_DEC, DT_INST_PROP(inst, f_pwm_dec)) |                       \
	 FIELD_PREP(L6470_CONFIG_F_PWM_INT, DT_INST_PROP(inst, f_pwm_int)))

/* Register width check of a devicetree property at build time */
#define L6470_CHECK_PROP(inst, prop, max)                                                          \
	BUILD_ASSERT(DT_INST_PROP(inst, prop) <= (max),                                            \
		     "L6470 " #prop " out of range for instance " #inst);

#define L6470_CHECK_PROPS(inst)                                                                    \
	L6470_CHECK_PROP(inst, kval_hold, 0xFF)                                                    \
	L6470_CHECK_PROP(inst, kval_run, 0xFF)                                                     \
	L6470_CHECK_PROP(inst, kval_acc, 0xFF)                                                     \
	L6470_CHECK_PROP(inst, kval_dec, 0xFF)                                                     \
	L6470_CHECK_PROP(inst, ocd_th, 0xF)                                                        \
	L6470_CHECK_PROP(inst, stall_th, 0x7F)                                                     \
	L6470_CHECK_PROP(inst, alarm_en, 0xFF)                                                     \
	L6470_CHECK_PROP(inst, k_therm, 0xF)                                                       \
	L6470_CHECK_PROP(inst, int_speed, 0x3FFF)                                                  \
	L6470_CHECK_PROP(inst, st_slp, 0xFF)                                                       \
	L6470_CHECK_PROP(inst, fn_slp_acc, 0xFF)                                                   \
	L6470_CHECK_PROP(inst, fn_slp_dec, 0xFF)                                                   \
	L6470_CHECK_PROP(inst, fs_spd, 0x3FF)                                                      \
	L6470_CHECK_PROP(inst, min_speed, 0xFFF)

#define L6470_REG_INIT(reg_, value_) {.reg = (reg_), .value = (value_)}

/* Written in this order after CONFIG; all are writable with the bridges in HiZ */
#define L6470_PARAMS(inst)                                                                         \
	static const struct l6470_reg_init l6470_params_##inst[] = {                               \
		L6470_REG_INIT(L6470_REG_KVAL_HOLD, DT_INST_PROP(inst, kval_hold)),                \
		L6470_REG_INIT(L6470_REG_KVAL_RUN, DT_INST_PROP(inst, kval_run)),                  \
		L6470_REG_INIT(L6470_REG_KVAL_ACC, DT_INST_PROP(inst, kval_acc)),                  \
		L6470_REG_INIT(L6470_REG_KVAL_DEC, DT_INST_PROP(inst, kval_dec)),                  \
		L6470_REG_INIT(L6470_REG_INT_SPEED, DT_INST_PROP(inst, int_speed)),                \
		L6470_REG_INIT(L6470_REG_ST_SLP, DT_INST_PROP(inst, st_slp)),                      \
		L6470_REG_INIT(L6470_REG_FN_SLP_ACC, DT_INST_PROP(inst, fn_slp_acc)),              \
		L6470_REG_INIT(L6470_REG_FN_SLP_DEC, DT_INST_PROP(inst, fn_slp_dec)),              \
		L6470_REG_INIT(L6470_REG_K_THERM, DT_INST_PROP(inst, k_therm)),                    \
		L6470_REG_INIT(L6470_REG_OCD_TH, DT_INST_PROP(inst, ocd_th)),                      \
		L6470_REG_INIT(L6470_REG_STALL_TH, DT_INST_PROP(inst, stall_th)),                  \
		L6470_REG_INIT(L6470_REG_FS_SPD, DT_INST_PROP(inst, fs_spd)),                      \
		L6470_REG_INIT(                                                                    \
			L6470_REG_MIN_SPEED,                                                       \
			DT_INST_PROP(inst, min_speed) |                                            \
				(DT_INST_PROP(inst, lspd_opt) ? L6470_MIN_SPEED_LSPD_OPT : 0)),    \
		L6470_REG_INIT(L6470_REG_ALARM_EN, DT_INST_PROP(inst, alarm_en)),                  \
	}

#define L6470_BUS_CONFIG(inst)                                                                     \
	COND_CODE_1(DT_INST_ON_BUS(inst, spi),                                                     \
		    (.spi = SPI_DT_SPEC_INST_GET(inst, L6470_SPI_OPERATION),                       \
		     .stby_rst_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, stby_rst_gpios, {0}),),       \
		    (.chain = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                 \
		     .position = DT_INST_REG_ADDR(inst),))

#define L6470_CHECK_POSITION(inst)                                                                 \
	COND_CODE_1(DT_INST_ON_BUS(inst, spi), (),                                                 \
		    (BUILD_ASSERT(DT_INST_REG_ADDR(inst) <                                         \
					  DT_PROP(DT_INST_PARENT(inst), chain_length),             \
				  "L6470 position beyond chain-length");))

#define L6470_DEFINE(inst)                                                                         \
	L6470_CHECK_PROPS(inst)                                                                    \
	L6470_CHECK_POSITION(inst)                                                                 \
	L6470_PARAMS(inst);                                                                        \
	static const struct l6470_config l6470_config_##inst = {                                   \
		L6470_BUS_CONFIG(inst)                                                             \
		.flag_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, flag_gpios, {0}),                      \
		.busy_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, busy_gpios, {0}),                      \
		.config = L6470_CONFIG_REG(inst),                                                  \
		.params = l6470_params_##inst,                                                     \
		.num_params = ARRAY_SIZE(l6470_params_##inst),                                     \
		.stepper_driver = DEVICE_DT_GET_OR_NULL(                                           \
			L6470_DT_CHILD_BY_COMPAT(DT_DRV_INST(inst), st_l6470_stepper_driver)),     \
		.motion_controller = DEVICE_DT_GET_OR_NULL(                                        \
			L6470_DT_CHILD_BY_COMPAT(DT_DRV_INST(inst), st_l6470_stepper_ctrl)),       \
	};                                                                                         \
	static struct l6470_data l6470_data_##inst;                                                \
	DEVICE_DT_INST_DEFINE(inst, l6470_init, NULL, &l6470_data_##inst, &l6470_config_##inst,    \
			      POST_KERNEL, CONFIG_STEPPER_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(L6470_DEFINE)
