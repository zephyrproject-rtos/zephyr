/*
 * Copyright (c) 2026 Cirrus Logic, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Core functions for Cirrus Logic CS40L26/27 haptic drivers
 */

#include "cs40l26.h"
#include <stdlib.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/haptics/cs40l26.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

LOG_MODULE_REGISTER(CS40L26, CONFIG_HAPTICS_LOG_LEVEL);

/* Register map */
#define CS40L26_REG_DEVID       0x00000000U
#define CS40L26_REG_REVID       0x00000004U
#define CS40L26_REG_OTPID       0x00000010U
#define CS40L26_REG_SFT_RESET   0x00000020U
#define CS40L26_REG_IRQ1_STATUS 0x00010004U
#define CS40L26_REG_IRQ1_EINT_1 0x00010010U
#define CS40L26_REG_IRQ1_MASK_1 0x00010110U
#define CS40L26_REG_DSP_MBOX_2  0x00013004U
#define CS40L26_REG_DSP_MBOX_8  0x0001301CU
#define CS40L26_REG_DSP_V1MBOX  0x00013020U

/* Masks */
#define CS40L26_MASK_F0_ENABLE   BIT(0)
#define CS40L26_MASK_REDC_ENABLE BIT(1)
#define CS40L26_MASK_ATTENUATION GENMASK(11, 9)
#define CS40L26_MASK_BUZ_BANK    BIT(7)

/* Unmasked interrupts */
#define CS40L26_DSP_VIRTUAL2_MBOX_WR_MASK1 BIT(31)
#define CS40L26_AMP_ERR_MASK1              BIT(27)
#define CS40L26_TEMP_ERR_MASK1             BIT(26)
#define CS40L26_BST_IPK_FLAG_MASK1         BIT(23)
#define CS40L26_BST_SHORT_ERR_MASK1        BIT(22)
#define CS40L26_BST_DCM_UVP_ERR_MASK1      BIT(21)
#define CS40L26_BST_OVP_ERR_MASK1          BIT(20)
#define CS40L26_IRQ_MASK1                                                                          \
	(CS40L26_DSP_VIRTUAL2_MBOX_WR_MASK1 | CS40L26_AMP_ERR_MASK1 | CS40L26_TEMP_ERR_MASK1 |     \
	 CS40L26_BST_IPK_FLAG_MASK1 | CS40L26_BST_SHORT_ERR_MASK1 |                                \
	 CS40L26_BST_DCM_UVP_ERR_MASK1 | CS40L26_BST_OVP_ERR_MASK1)

/* Inbound mailbox commands */
#define CS40L26_MBOX_PREVENT_HIBERNATION 0x02000003U
#define CS40L26_MBOX_ALLOW_HIBERNATION   0x02000004U
#define CS40L26_MBOX_PAUSE_PLAYBACK      0x05000000U
#define CS40L26_MBOX_F0_EST              0x07000001U
#define CS40L26_MBOX_REDC_EST            0x07000002U

/* Wavetable commands */
#define CS40L26_ROM_BANK_CMD 0x01800000
#define CS40L26_BUZ_BANK_CMD 0x01800080

/* Outbound mailbox codes */
#define CS40L26_HAPTIC_COMPLETE_MBOX 0x01000000U
#define CS40L26_HAPTIC_COMPLETE_GPIO 0x01000001U
#define CS40L26_HAPTIC_COMPLETE_I2S  0x01000002U
#define CS40L26_HAPTIC_TRIGGER_MBOX  0x01000010U
#define CS40L26_HAPTIC_TRIGGER_GPIO  0x01000011U
#define CS40L26_HAPTIC_TRIGGER_I2S   0x01000012U
#define CS40L26_AWAKE                0x02000002U
#define CS40L26_F0_EST_START         0x07000011U
#define CS40L26_F0_EST_DONE          0x07000021U
#define CS40L26_REDC_EST_START       0x07000012U
#define CS40L26_REDC_EST_DONE        0x07000022U
#define CS40L26_PANIC                0x0C000000U

/* Miscellaneous codes */
#define CS40L26_SFT_RESET     0x5A000000U
#define CS40L26_MBOX_OVERFLOW 0x00000006U
#define CS40L26_DSP_STANDBY   0x00000002U

/* Timing specifications */
#define CS40L26_T_RLPW              K_MSEC(1)
#define CS40L26_T_IRS               K_USEC(5000)
#define CS40L26_T_IW                K_USEC(1500)
#define CS40L26_T_DEBOUNCE          K_USEC(500)
#define CS40L26_T_WAIT              K_MSEC(5000)
#define CS40L26_T_DEFAULT_DELAY     K_MSEC(1)
#define CS40L26_T_MBOX_CLEAR        K_MSEC(10)
#define CS40L26_T_RESCHEDULE        K_MSEC(1)
#define CS40L26_T_POLL              K_MSEC(1)
#define CS40L26_T_REDC              K_MSEC(1000)
#define CS40L26_T_F0                K_MSEC(2500)
#define CS40L26_T_CALIBRATION_START K_MSEC(1000)

/* Miscellaneous helpers */
#define CS40L26_NUM_IRQ1_INT            5
#define CS40L26_LOGGER_SRC_STEP         12
#define CS40L26_LOGGER_TYPE_STEP        4
#define CS40L26_MAX_GAIN                100
#define CS40L26_MAX_ATTENUATION         0x7FFFFF
#define CS40L26_NUM_ROM_EFFECTS         39
#define CS40L26_NUM_BUZ_EFFECTS         1
#define CS40L26_FLASH_MEMORY_ERASED     0xFFFFFFFF
#define CS40L26_DISABLE_TRIGGER         0x000001FF
#define CS40L26_GPIO_EVENT_OFFSET       4
#define CS40L26_SUPPORTED_TRIGGER_TYPES (HAPTICS_TRIGGER_RISING | HAPTICS_TRIGGER_FALLING)

enum cs40l26_gpios {
	CS40L26_GPIO1 = 1,
	CS40L26_GPIO2,
	CS40L26_GPIO3,
	CS40L26_GPIO4,
};

static const uint8_t cs40l26_trigger_offsets[CS40L26_GPIO4 + 1] = {
	[CS40L26_GPIO1] = 0x00,
	[CS40L26_GPIO2] = 0x08,
	[CS40L26_GPIO3] = 0x10,
	[CS40L26_GPIO4] = 0x18,
};

enum cs40l26_monitor {
	CS40L26_MONITOR_BEMF,
	CS40L26_MONITOR_VBST,
	CS40L26_MONITOR_VOUT,
};

static const struct cs40l26_sensor cs40l26_sensors[] = {
	[HAPTICS_MONITOR_BEMF] = {.is_signed = true,
				  .n = 23,
				  .m = 0,
				  .full_scale = {.val1 = 12, .val2 = 300000}},
	[HAPTICS_MONITOR_VBST] = {.is_signed = false,
				  .n = 24,
				  .m = 0,
				  .full_scale = {.val1 = 14, .val2 = 0}},
	[HAPTICS_MONITOR_VOUT] = {.is_signed = true,
				  .n = 23,
				  .m = 0,
				  .full_scale = {.val1 = 12, .val2 = 300000}},
};

static const struct cs40lxx_multi_write cs40l26_irq_clear[] = {
	{.addr = CS40L26_REG_IRQ1_EINT_1,
	 CS40LXX_MULTI_WRITE_BE32(0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU)},
};

static const struct cs40lxx_multi_write cs40l26_irq_masks[] = {
	{.addr = CS40L26_REG_IRQ1_MASK_1,
	 CS40LXX_MULTI_WRITE_BE32(~CS40L26_IRQ_MASK1, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU,
				  0xFFFFFFFFU)},
};

static const struct cs40lxx_multi_write cs40l26_pseq[] = {
	{.addr = CS40L26_REG_PM_POWER_ON_SEQUENCE,
	 CS40LXX_MULTI_WRITE_BE32(0x00000001U, 0x00011073U, 0x000FFFFFU, 0x000304FFU, 0x00FFFFFFU,
				  0x000304FFU, 0x00FFFFFFU, 0x000304FFU, 0x00FFFFFFU, 0x000304FFU,
				  0x00FFFFFFU)},
};

static int cs40l26_poll(const struct device *const dev, const uint32_t addr, const uint32_t val,
			const k_timeout_t timeout)
{
	const struct cs40l26_config *const config = dev->config;
	const k_timepoint_t end = sys_timepoint_calc(timeout);
	uint32_t reg_val;
	int ret;

	do {
		ret = cs40lxx_read(&config->io_bus, addr, &reg_val);
		if (ret < 0) {
			return ret;
		}

		if (reg_val == val) {
			return 0;
		}

		(void)k_sleep(CS40L26_T_POLL);
	} while (!sys_timepoint_expired(end));

	LOG_INST_DBG(config->log, "timed out polling 0x%08x, expected 0x%08x but received 0x%08x",
		     addr, val, reg_val);

	return -ETIME;
}

static inline bool cs40l26_valid_wavetable_source(const struct device *const dev,
						  const enum haptics_source src,
						  const union haptics_config *const cfg)
{
	if (cfg == NULL) {
		return false;
	}

	switch ((int)src) {
	case HAPTICS_SOURCE_ROM:
		return cfg->idx < CS40L26_NUM_ROM_EFFECTS;
	case CS40L26_SOURCE_BUZ:
		return cfg->idx < CS40L26_NUM_BUZ_EFFECTS;
	default:
		return false;
	}
}

static int cs40l26_write_mailbox(const struct device *const dev, const uint32_t mailbox_command)
{
	const struct cs40l26_config *const config = dev->config;
	const k_timepoint_t end = sys_timepoint_calc(CS40L26_T_IW);
	int ret;

	do {
		ret = cs40lxx_write(&config->io_bus, CS40L26_REG_DSP_V1MBOX, mailbox_command);
		if (ret >= 0) {
			return cs40l26_poll(dev, CS40L26_REG_DSP_V1MBOX, 0, CS40L26_T_MBOX_CLEAR);
		}

		(void)k_sleep(CS40L26_T_DEFAULT_DELAY);
	} while (!sys_timepoint_expired(end));

	LOG_INST_DBG(config->log, "failed write to mailbox (%d)", ret);

	return -ETIME;
}

static int cs40l26_increment_mailbox(const struct device *const dev, uint32_t *const mbox_ptr)
{
	if (*mbox_ptr < CS40L26_REG_DSP_MBOX_8) {
		*mbox_ptr += CS40LXX_REGISTER_WIDTH;
	} else {
		*mbox_ptr = CS40L26_REG_DSP_MBOX_2;
	}

	return cs40l26_firmware_write(dev, CS40L26_REG_MAILBOX_QUEUE_RD, *mbox_ptr);
}

static int cs40l26_poll_mailbox(const struct device *const dev, const uint32_t mailbox_command,
				const k_timeout_t timeout)
{
	uint32_t mbox_rd_ptr;
	int ret;

	ret = cs40l26_firmware_read(dev, CS40L26_REG_MAILBOX_QUEUE_RD, &mbox_rd_ptr);
	if (ret < 0) {
		return ret;
	}

	ret = cs40l26_poll(dev, mbox_rd_ptr, mailbox_command, timeout);
	if (ret < 0) {
		return ret;
	}

	return cs40l26_increment_mailbox(dev, &mbox_rd_ptr);
}

static int cs40l26_reset_mailbox(const struct device *const dev)
{
	uint32_t mbox_ptr;
	int ret;

	ret = cs40l26_firmware_read(dev, CS40L26_REG_MAILBOX_QUEUE_WT, &mbox_ptr);
	if (ret < 0) {
		return ret;
	}

	return cs40l26_firmware_write(dev, CS40L26_REG_MAILBOX_QUEUE_RD, mbox_ptr);
}

static int cs40l26_trigger_config(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	int ret;

	for (int i = 0; i < config->num_triggers; i++) {
		ret = gpio_pin_configure_dt(&config->trigger_gpios[i], GPIO_OUTPUT_LOW);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static void cs40l26_error_callback(const struct device *const dev, const uint32_t error_bitmask)
{
	struct cs40l26_data *const data = dev->data;

	if (data->error_callback != NULL) {
		data->error_callback(dev, error_bitmask, data->user_data);
	}
}

static int cs40l26_process_mailbox(const struct device *const dev)
{
	uint32_t mbox_rd_ptr, mbox_status, mbox_val, mbox_wt_ptr;
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	ret = cs40l26_firmware_read(dev, CS40L26_REG_MAILBOX_STATUS, &mbox_status);
	if (ret < 0) {
		return ret;
	}

	ret = cs40l26_firmware_read(dev, CS40L26_REG_MAILBOX_QUEUE_RD, &mbox_rd_ptr);
	if (ret < 0) {
		return ret;
	}

	ret = cs40l26_firmware_read(dev, CS40L26_REG_MAILBOX_QUEUE_WT, &mbox_wt_ptr);
	if (ret < 0) {
		return ret;
	}

	if (mbox_status == CS40L26_MBOX_OVERFLOW) {
		LOG_INST_DBG(config->log, "mailbox overflow");
	}

	do {
		ret = cs40lxx_read(&config->io_bus, mbox_rd_ptr, &mbox_val);
		if (ret < 0) {
			return ret;
		}

		switch (mbox_val) {
		case CS40L26_HAPTIC_COMPLETE_MBOX:
			LOG_INST_DBG(config->log, "completed mailbox playback");
			break;
		case CS40L26_HAPTIC_COMPLETE_GPIO:
			LOG_INST_DBG(config->log, "completed trigger playback");
			break;
		case CS40L26_HAPTIC_TRIGGER_MBOX:
			LOG_INST_DBG(config->log, "started mailbox playback");
			break;
		case CS40L26_HAPTIC_TRIGGER_GPIO:
			LOG_INST_DBG(config->log, "started trigger playback");
			break;
		case CS40L26_AWAKE:
			LOG_INST_DBG(config->log, "%s awake", dev->name);
			break;
		case CS40L26_REDC_EST_START:
			LOG_INST_DBG(config->log, "started ReDC calibration");
			break;
		case CS40L26_REDC_EST_DONE:
			LOG_INST_DBG(config->log, "completed ReDC calibration");
			k_sem_give(&data->calibration_semaphore);
			break;
		case CS40L26_F0_EST_START:
			LOG_INST_DBG(config->log, "started F0 calibration");
			break;
		case CS40L26_F0_EST_DONE:
			LOG_INST_DBG(config->log, "completed F0 calibration");
			k_sem_give(&data->calibration_semaphore);
			break;
		case CS40L26_PANIC:
			LOG_INST_WRN(config->log, "device panic: 0x%08X", mbox_val);
			return 0;
		default:
			LOG_INST_DBG(config->log, "unexpected mailbox code: %08x", mbox_val);
			break;
		}

		ret = cs40l26_increment_mailbox(dev, &mbox_rd_ptr);
		if (ret < 0) {
			return ret;
		}
	} while (mbox_rd_ptr != mbox_wt_ptr);

	return cs40lxx_write(&config->io_bus, CS40L26_REG_IRQ1_EINT_1,
			     CS40L26_DSP_VIRTUAL2_MBOX_WR_MASK1);
}

static int cs40l26_process_interrupts(const struct device *const dev,
				      const uint32_t *const irq_ints)
{
	const struct cs40l26_config *const config = dev->config;
	uint32_t error_bitmask = 0;
	int ret;

	if (FIELD_GET(CS40L26_AMP_ERR_MASK1, irq_ints[0]) > 0) {
		LOG_INST_WRN(config->log, "amplifier short detected");

		error_bitmask |= HAPTICS_ERROR_OVERCURRENT;

		ret = cs40lxx_write(&config->io_bus, CS40L26_REG_IRQ1_EINT_1,
				    CS40L26_AMP_ERR_MASK1);
		if (ret < 0) {
			return ret;
		}
	}

	if (FIELD_GET(CS40L26_TEMP_ERR_MASK1, irq_ints[0]) > 0) {
		LOG_INST_WRN(config->log, "overtemperature detected");

		error_bitmask |= HAPTICS_ERROR_OVERTEMPERATURE;

		ret = cs40lxx_write(&config->io_bus, CS40L26_REG_IRQ1_EINT_1,
				    CS40L26_TEMP_ERR_MASK1);
		if (ret < 0) {
			return ret;
		}
	}

	if (FIELD_GET(CS40L26_BST_IPK_FLAG_MASK1, irq_ints[0]) > 0) {
		LOG_INST_WRN(config->log, "current limited");

		/* This is not a fatal error, so don't add it to the error bitmask. */
		ret = cs40lxx_write(&config->io_bus, CS40L26_REG_IRQ1_EINT_1,
				    CS40L26_BST_IPK_FLAG_MASK1);
		if (ret < 0) {
			return ret;
		}
	}

	if (FIELD_GET(CS40L26_BST_SHORT_ERR_MASK1, irq_ints[0]) > 0) {
		LOG_INST_WRN(config->log, "inductor short detected");

		error_bitmask |= HAPTICS_ERROR_OVERCURRENT;

		ret = cs40lxx_write(&config->io_bus, CS40L26_REG_IRQ1_EINT_1,
				    CS40L26_BST_SHORT_ERR_MASK1);
		if (ret < 0) {
			return ret;
		}
	}

	if (FIELD_GET(CS40L26_BST_DCM_UVP_ERR_MASK1, irq_ints[0]) > 0) {
		LOG_INST_WRN(config->log, "boost undervoltage detected");

		error_bitmask |= HAPTICS_ERROR_UNDERVOLTAGE;

		ret = cs40lxx_write(&config->io_bus, CS40L26_REG_IRQ1_EINT_1,
				    CS40L26_BST_DCM_UVP_ERR_MASK1);
		if (ret < 0) {
			return ret;
		}
	}

	if (FIELD_GET(CS40L26_BST_OVP_ERR_MASK1, irq_ints[0]) > 0) {
		LOG_INST_WRN(config->log, "boost overvoltage detected");

		error_bitmask |= HAPTICS_ERROR_OVERVOLTAGE;

		ret = cs40lxx_write(&config->io_bus, CS40L26_REG_IRQ1_EINT_1,
				    CS40L26_BST_OVP_ERR_MASK1);
		if (ret < 0) {
			return ret;
		}
	}

	if (error_bitmask != 0) {
		cs40l26_error_callback(dev, error_bitmask);
	}

	return 0;
}

static int cs40l26_retrieve_interrupt_statuses(const struct device *const dev,
					       uint32_t *const irq_ints)
{
	const struct cs40l26_config *const config = dev->config;
	uint32_t irq_masks[CS40L26_NUM_IRQ1_INT];
	int ret;

	ret = cs40lxx_burst_read(&config->io_bus, CS40L26_REG_IRQ1_EINT_1, irq_ints,
				 CS40L26_NUM_IRQ1_INT);
	if (ret < 0) {
		return ret;
	}

	ret = cs40lxx_burst_read(&config->io_bus, CS40L26_REG_IRQ1_MASK_1, irq_masks,
				 CS40L26_NUM_IRQ1_INT);
	if (ret < 0) {
		return ret;
	}

	for (int i = 0; i < CS40L26_NUM_IRQ1_INT; i++) {
		irq_ints[i] &= ~irq_masks[i];
	}

	return 0;
}

static void cs40l26_interrupt_worker(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct cs40l26_data *data = CONTAINER_OF(dwork, struct cs40l26_data, interrupt_worker);
	const struct device *const dev = data->dev;
	const struct cs40l26_config *const config = dev->config;
	uint32_t irq1_status, irq_ints[CS40L26_NUM_IRQ1_INT];
	int ret;

	if (gpio_pin_get_dt(&config->interrupt_gpio) != 1) {
		return;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return;
	}

	ret = cs40lxx_read(&config->io_bus, CS40L26_REG_IRQ1_STATUS, &irq1_status);
	if (ret < 0) {
		goto error_pm;
	}

	if (irq1_status == 0) {
		LOG_INST_DBG(config->log, "IRQ unset in interrupt worker");
		goto error_pm;
	}

	ret = cs40l26_retrieve_interrupt_statuses(data->dev, irq_ints);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "failed to read IRQ registers (%d)", ret);
		goto error_pm;
	}

	ret = cs40l26_process_interrupts(data->dev, irq_ints);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "failed to process non-mailbox interrupts (%d)", ret);
		goto error_pm;
	}

	if (FIELD_GET(CS40L26_DSP_VIRTUAL2_MBOX_WR_MASK1, irq_ints[0]) > 0) {
		ret = cs40l26_process_mailbox(data->dev);
		if (ret < 0) {
			LOG_INST_DBG(config->log, "failed to process mailbox interrupts (%d)", ret);
			goto error_pm;
		}
	}

	ret = cs40lxx_read(&config->io_bus, CS40L26_REG_IRQ1_STATUS, &irq1_status);
	if (ret < 0) {
		goto error_pm;
	}

	if (irq1_status != 0) {
		LOG_INST_DBG(config->log, "IRQ still set in interrupt worker");

		ret = k_work_schedule(dwork, CS40L26_T_RESCHEDULE);
		if (ret < 0) {
			LOG_INST_DBG(config->log, "failed to resubmit worker (%d)", ret);
		}
	}

error_pm:
	(void)pm_device_runtime_put(dev);
}

static void cs40l26_interrupt_handler(const struct device *port, struct gpio_callback *cb,
				      uint32_t pins)
{
	struct cs40l26_data *const data = CONTAINER_OF(cb, struct cs40l26_data, interrupt_callback);
	const struct device *const dev = data->dev;
	__maybe_unused const struct cs40l26_config *const config = dev->config;
	int ret;

	ret = k_work_schedule(&data->interrupt_worker, CS40L26_T_DEBOUNCE);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "failed to queue interrupt worker (%d)", ret);
	}
}

static int cs40l26_irq_config(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	ret = gpio_pin_configure_dt(&config->interrupt_gpio, GPIO_INPUT);
	if (ret < 0) {
		return ret;
	}

	ret = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret < 0) {
		return ret;
	}

	ret = cs40lxx_raw_multi_write(&config->io_bus, cs40l26_irq_masks,
				      ARRAY_SIZE(cs40l26_irq_masks));
	if (ret < 0) {
		return ret;
	}

	ret = cs40lxx_raw_multi_write(&config->io_bus, cs40l26_irq_clear,
				      ARRAY_SIZE(cs40l26_irq_clear));
	if (ret < 0) {
		return ret;
	}

	gpio_init_callback(&data->interrupt_callback, cs40l26_interrupt_handler,
			   BIT(config->interrupt_gpio.pin));

	return gpio_add_callback_dt(&config->interrupt_gpio, &data->interrupt_callback);
}

static int cs40l26_click_compensation(const struct device *const dev)
{
	__maybe_unused const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	if (!IS_ENABLED(CONFIG_HAPTICS_CS40L26_CLICK_COMPENSATION)) {
		return 0;
	}

	if (data->calibration.redc == 0 && data->calibration.f0 == 0) {
		LOG_INST_WRN(config->log, "no calibration data provided (%d)", -EINVAL);
		return 0;
	}

	ret = cs40l26_firmware_write(dev, CS40L26_REG_VIBEGEN_F0_OTP_STORED, data->calibration.f0);
	if (ret < 0) {
		return ret;
	}

	ret = cs40l26_firmware_write(dev, CS40L26_REG_VIBEGEN_REDC_OTP_STORED,
				     data->calibration.redc);
	if (ret < 0) {
		return ret;
	}

	return cs40l26_firmware_write(dev, CS40L26_REG_VIBEGEN_COMPENSATION_ENABLE,
				      CS40L26_MASK_F0_ENABLE | CS40L26_MASK_REDC_ENABLE);
}

static inline bool cs40l26_is_memory_erased(const struct cs40l26_calibration *const calibration)
{
	return (calibration->f0 == CS40L26_FLASH_MEMORY_ERASED &&
		calibration->redc == CS40L26_FLASH_MEMORY_ERASED);
}

static int cs40l26_load_calibration(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	struct cs40l26_calibration calibration = {};
	int ret;

	ret = pm_device_runtime_get(config->flash);
	if (ret < 0) {
		return ret;
	}

	ret = flash_read(config->flash, config->flash_offset, &calibration, sizeof(calibration));
	if (ret < 0) {
		LOG_INST_DBG(config->log, "failed read from flash storage (%d)", ret);
	} else if (cs40l26_is_memory_erased(&calibration)) {
		LOG_INST_WRN(config->log, "calibration data not found (%d)", -EINVAL);
	} else {
		data->calibration = calibration;
	}

	(void)pm_device_runtime_put(config->flash);

	return ret;
}

static int cs40l26_store_calibration(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	struct cs40l26_calibration calibration = {};
	int ret;

	ret = pm_device_runtime_get(config->flash);
	if (ret < 0) {
		return ret;
	}

	ret = flash_read(config->flash, config->flash_offset, &calibration, sizeof(calibration));
	if (ret < 0) {
		goto exit_pm;
	}

	if (!cs40l26_is_memory_erased(&calibration)) {
		LOG_INST_WRN(config->log, "skipping flash write, would overwrite data");
		goto exit_pm;
	}

	ret = flash_write(config->flash, config->flash_offset, &data->calibration,
			  sizeof(data->calibration));

exit_pm:
	(void)pm_device_runtime_put(config->flash);

	return ret;
}

static int cs40l26_calibrate_f0(const struct device *const dev, uint32_t *const f0)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	ret = cs40l26_write_mailbox(dev, CS40L26_MBOX_F0_EST);
	if (ret < 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_INTERRUPT) && config->interrupt_gpio.port != NULL) {
		ret = k_sem_take(&data->calibration_semaphore, CS40L26_T_F0);
	} else {
		ret = cs40l26_poll_mailbox(dev, CS40L26_F0_EST_START, CS40L26_T_CALIBRATION_START);
		if (ret < 0) {
			LOG_INST_DBG(config->log, "timed out waiting for F0 start (%d)", ret);
			return ret;
		}

		ret = cs40l26_poll_mailbox(dev, CS40L26_F0_EST_DONE, CS40L26_T_F0);
	}
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for F0 complete (%d)", ret);
		return ret;
	}

	return cs40l26_firmware_read(dev, CS40L26_REG_F0_EST, f0);
}

static int cs40l26_calibrate_redc(const struct device *const dev, uint32_t *const redc)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	ret = cs40l26_write_mailbox(dev, CS40L26_MBOX_REDC_EST);
	if (ret < 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_INTERRUPT) && config->interrupt_gpio.port != NULL) {
		ret = k_sem_take(&data->calibration_semaphore, CS40L26_T_REDC);
	} else {
		ret = cs40l26_poll_mailbox(dev, CS40L26_REDC_EST_START,
					   CS40L26_T_CALIBRATION_START);
		if (ret < 0) {
			LOG_INST_DBG(config->log, "timed out waiting for ReDC start (%d)", ret);
			return ret;
		}

		ret = cs40l26_poll_mailbox(dev, CS40L26_REDC_EST_DONE, CS40L26_T_REDC);
	}
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for ReDC complete (%d)", ret);
		return ret;
	}

	return cs40l26_firmware_read(dev, CS40L26_REG_RE_EST_STATUS, redc);
}

static int cs40l26_run_calibration(const struct device *const dev, uint32_t *const redc,
				   uint32_t *const f0)
{
	int ret;

	ret = cs40l26_calibrate_redc(dev, redc);
	if (ret < 0) {
		return ret;
	}

	ret = cs40l26_firmware_write(dev, CS40L26_REG_F0_EST_REDC, *redc);
	if (ret < 0) {
		return ret;
	}

	return cs40l26_calibrate_f0(dev, f0);
}

static int cs40l26_timeout_config(const struct device *const dev)
{
	uint32_t pm_active_timeout, pm_stdby_timeout;
	int ret;

	pm_active_timeout = (uint32_t)CONFIG_HAPTICS_CS40L26_PM_ACTIVE_TIMEOUT_MS * 32768 / 1000;
	pm_stdby_timeout = (uint32_t)CONFIG_HAPTICS_CS40L26_PM_STDBY_TIMEOUT_MS * 32768 / 1000;

	ret = cs40l26_firmware_write(dev, CS40L26_REG_PM_ACTIVE_TIMEOUT, pm_active_timeout);
	if (ret < 0) {
		return ret;
	}

	return cs40l26_firmware_write(dev, CS40L26_REG_PM_STDBY_TIMEOUT, pm_stdby_timeout);
}

static int cs40l26_dsp_config(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	int ret;

	ret = cs40l26_timeout_config(dev);
	if (ret < 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_FLASH) && config->flash != NULL) {
		ret = cs40l26_load_calibration(dev);
		if (ret < 0) {
			return ret;
		}
	}

	ret = cs40l26_click_compensation(dev);
	if (ret < 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_DYNAMIC_F0)) {
		return cs40l26_firmware_write(dev, CS40L26_REG_DYNAMIC_F0_ENABLED, 1);
	}

	return 0;
}

static int cs40l26_fingerprint(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	uint32_t otpid, ids[2];
	int ret;

	ret = cs40lxx_burst_read(&config->io_bus, CS40L26_REG_DEVID, ids, ARRAY_SIZE(ids));
	if (ret < 0) {
		return ret;
	}

	ret = cs40lxx_read(&config->io_bus, CS40L26_REG_OTPID, &otpid);
	if (ret < 0) {
		return ret;
	}

	if (ids[0] != config->dev_id) {
		LOG_INST_ERR(config->log, "device compatible mismatch: 0x%05X", ids[0]);
		return -ENOTSUP;
	}

	if ((config->dev_id == CS40L26_DEVID_A1 && ids[1] != CS40L26_REVID_A1) ||
	    (config->dev_id == CS40L27_DEVID_B2 && ids[1] != CS40L27_REVID_B2)) {
		LOG_INST_ERR(config->log, "unsupported revision: 0x%02X", ids[1]);
		return -ENOTSUP;
	}

	if (!IN_RANGE(otpid, CS40L26_OTPID_MIN, CS40L26_OTPID_MAX)) {
		LOG_INST_ERR(config->log, "unsupported OTP revision: 0x%01X", otpid);
		return -ENOTSUP;
	}

	data->rev_id = FIELD_GET(GENMASK(7, 0), ids[1]);

	LOG_INST_INF(config->log, "Cirrus Logic CS40L%02X Revision %X (OTP %01X)",
		     (uint8_t)FIELD_GET(GENMASK(11, 4), config->dev_id), data->rev_id, otpid);

	return 0;
}

static int cs40l26_reset(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	uint32_t halo_state;
	int ret;

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_RESET) && config->reset_gpio.port != NULL) {
		ret = gpio_pin_set_dt(&config->reset_gpio, 1);
		if (ret < 0) {
			return ret;
		}

		(void)k_sleep(CS40L26_T_RLPW);

		ret = gpio_pin_set_dt(&config->reset_gpio, 0);
	} else {
		ret = cs40lxx_write(&config->io_bus, CS40L26_REG_SFT_RESET, CS40L26_SFT_RESET);
	}
	if (ret < 0) {
		return ret;
	}

	(void)k_sleep(CS40L26_T_IRS);

	ret = cs40l26_fingerprint(dev);
	if (ret < 0) {
		return ret;
	}

	ret = cs40l26_firmware_read(dev, CS40L26_REG_HALO_STATE, &halo_state);
	if (ret < 0) {
		return ret;
	}

	if (halo_state != CS40L26_DSP_STANDBY) {
		LOG_INST_DBG(config->log, "expected DSP in standby after reset: %u", halo_state);
		return -ENODEV;
	}

	return cs40l26_reset_mailbox(dev);
}

static int cs40l26_bringup(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	int ret;

	/*
	 * Prevent the device from entering hibernation, or wake up the device if hibernating.
	 * There is no subsequent call to allow hibernation because the runtime PM framework
	 * will handle it if enabled.
	 */
	ret = cs40l26_write_mailbox(dev, CS40L26_MBOX_PREVENT_HIBERNATION);
	if (ret < 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_RESET) && config->reset_gpio.port != NULL) {
		ret = gpio_pin_configure_dt(&config->reset_gpio, GPIO_OUTPUT);
		if (ret < 0) {
			return ret;
		}
	}

	ret = cs40l26_reset(dev);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "failed reset (%d)", ret);
		return ret;
	}

	ret = cs40l26_firmware_multi_write(dev, cs40l26_pseq, ARRAY_SIZE(cs40l26_pseq));
	if (ret < 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_INTERRUPT) && config->interrupt_gpio.port != NULL) {
		ret = cs40l26_irq_config(dev);
		if (ret < 0) {
			LOG_INST_DBG(config->log, "failed IRQ configuration (%d)", ret);
			return ret;
		}
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_TRIGGER) && config->trigger_gpios != NULL) {
		ret = cs40l26_trigger_config(dev);
		if (ret < 0) {
			LOG_INST_DBG(config->log, "failed trigger configuration (%d)", ret);
			return ret;
		}
	}

	return cs40l26_dsp_config(dev);
}

static int cs40l26_calibrate(const struct device *dev, const uint32_t routine)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	uint32_t f0 = 0, redc = 0;
	int ret;

	ARG_UNUSED(routine);

	if (!IS_ENABLED(CONFIG_HAPTICS_CS40L26_CALIBRATION)) {
		LOG_INST_DBG(config->log, "calibration is disabled");
		return -EPERM;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->lock, CS40L26_T_WAIT);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for lock (%d)", ret);
		goto error_pm;
	}

	if (config->interrupt_gpio.port == NULL) {
		ret = cs40l26_reset_mailbox(dev);
		if (ret < 0) {
			goto error_mutex;
		}
	}

	ret = cs40l26_run_calibration(dev, &redc, &f0);
	if (ret < 0) {
		goto error_mutex;
	}

	data->calibration.redc = redc;
	data->calibration.f0 = f0;

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_FLASH) && config->flash != NULL) {
		ret = cs40l26_store_calibration(dev);
		if (ret < 0) {
			goto error_mutex;
		}
	}

	ret = cs40l26_click_compensation(dev);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "failed to update click compensation (%d)", ret);
	}

error_mutex:
	(void)k_mutex_unlock(&data->lock);

error_pm:
	(void)pm_device_runtime_put(dev);

	return ret;
}

int cs40l26_configure_buzz(const struct device *const dev, const uint32_t frequency,
			   const uint8_t level, const uint32_t duration)
{
	__maybe_unused const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->lock, CS40L26_T_WAIT);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for lock (%d)", ret);
		goto error_pm;
	}

	ret = cs40l26_firmware_write(dev, CS40L26_REG_BUZZ_FREQ, frequency);
	if (ret < 0) {
		goto error_mutex;
	}

	ret = cs40l26_firmware_write(dev, CS40L26_REG_BUZZ_LEVEL, level);
	if (ret < 0) {
		goto error_mutex;
	}

	ret = cs40l26_firmware_write(dev, CS40L26_REG_BUZZ_DURATION, duration);

error_mutex:
	(void)k_mutex_unlock(&data->lock);

error_pm:
	(void)pm_device_runtime_put(dev);

	return ret;
}

static int cs40l26_monitor_get(const struct device *dev, const enum haptics_monitor monitor,
			       const enum haptics_monitor_type type, struct sensor_value *const val)
{
	__maybe_unused const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	struct sensor_value full_scale;
	uint32_t reading;
	int offset, ret;

	if (type >= HAPTICS_MONITOR_TYPE_SINGLE) {
		LOG_INST_DBG(config->log, "unsupported haptics monitor type %d", type);
		return -ENOTSUP;
	}

	offset = type * CS40L26_LOGGER_TYPE_STEP;

	switch (monitor) {
	case HAPTICS_MONITOR_BEMF:
		offset += (CS40L26_MONITOR_BEMF * CS40L26_LOGGER_SRC_STEP);
		break;
	case HAPTICS_MONITOR_VBST:
		offset += (CS40L26_MONITOR_VBST * CS40L26_LOGGER_SRC_STEP);
		break;
	case HAPTICS_MONITOR_VOUT:
		offset += (CS40L26_MONITOR_VOUT * CS40L26_LOGGER_SRC_STEP);
		break;
	default:
		LOG_INST_DBG(config->log, "unsupported haptics monitor %d", monitor);
		return -ENOTSUP;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->lock, CS40L26_T_WAIT);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for lock (%d)", ret);
		goto error_pm;
	}

	ret = cs40l26_firmware_read_offset(dev, CS40L26_REG_LOGGER_DATA, &reading, offset);

	(void)k_mutex_unlock(&data->lock);

error_pm:
	(void)pm_device_runtime_put(dev);

	if (ret >= 0) {
		ret = sensor_value_from_fixed_point(val, reading, cs40l26_sensors[monitor].m,
						    cs40l26_sensors[monitor].n,
						    cs40l26_sensors[monitor].is_signed);
		if (ret < 0) {
			LOG_INST_DBG(config->log, "failed fixed-point conversion (%d)", ret);
			return ret;
		}

		full_scale = cs40l26_sensors[monitor].full_scale;

		ret = sensor_value_multiply(val, &full_scale, val);
	}

	return ret;
}

static int cs40l26_monitor_set(const struct device *dev, const enum haptics_monitor monitor,
			       const bool enable)
{
	__maybe_unused const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	if (monitor != HAPTICS_MONITOR_ALL) {
		LOG_INST_DBG(config->log, "unsupported haptics monitor %d", monitor);
		return -ENOTSUP;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->lock, CS40L26_T_WAIT);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for lock (%d)", ret);
		goto error_pm;
	}

	ret = cs40l26_firmware_write(dev, CS40L26_REG_LOGGER_ENABLE, (uint32_t)enable);

	(void)k_mutex_unlock(&data->lock);

error_pm:
	(void)pm_device_runtime_put(dev);

	return ret;
}

static int cs40l26_register_error_callback(const struct device *dev, haptics_error_callback_t cb,
					   void *const user_data)
{
	struct cs40l26_data *const data = dev->data;

	data->error_callback = cb;
	data->user_data = user_data;

	return 0;
}

static int cs40l26_select_source(const struct device *dev, const enum haptics_source src,
				 const union haptics_config *const cfg)
{
	__maybe_unused const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	uint32_t output;
	int ret;

	switch ((int)src) {
	case HAPTICS_SOURCE_ROM:
		output = CS40L26_ROM_BANK_CMD;
		break;
	case CS40L26_SOURCE_BUZ:
		output = CS40L26_BUZ_BANK_CMD;
		break;
	default:
		LOG_INST_DBG(config->log, "unsupported haptics source %d", src);
		return -ENOTSUP;
	}

	if (cfg == NULL) {
		LOG_INST_DBG(config->log, "idx required for supported haptic sources");
		return -EINVAL;
	}

	if (!cs40l26_valid_wavetable_source(dev, src, cfg)) {
		LOG_INST_DBG(config->log, "invalid wavetable selection");
		return -EINVAL;
	}

	output |= cfg->idx;

	ret = k_mutex_lock(&data->lock, CS40L26_T_WAIT);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for lock (%d)", ret);
		return ret;
	}

	data->output = output;

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static int cs40l26_set_level(const struct device *dev, const enum haptics_source src,
			     const union haptics_config *const cfg, const uint32_t level)
{
	__maybe_unused const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	ARG_UNUSED(cfg);

	if (src != HAPTICS_SOURCE_ALL) {
		LOG_INST_DBG(config->log, "unsupported haptics source %d", src);
		return -ENOTSUP;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->lock, CS40L26_T_WAIT);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for lock (%d)", ret);
		goto error_pm;
	}

	ret = cs40l26_firmware_write(dev, CS40L26_REG_SOURCE_ATTENUATION, level);

	(void)k_mutex_unlock(&data->lock);

error_pm:
	(void)pm_device_runtime_put(dev);

	return ret;
}

static int cs40l26_set_trigger(const struct device *dev, const uint32_t trigger,
			       const uint32_t type, const enum haptics_source src,
			       const union haptics_config *const cfg, const uint32_t level)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	uint32_t playback;
	uint8_t offset;
	int ret;

	if (!IS_ENABLED(CONFIG_HAPTICS_CS40L26_TRIGGER)) {
		return -ENOTSUP;
	}

	if (trigger >= config->num_triggers) {
		LOG_INST_DBG(config->log, "invalid trigger %u", trigger);
		return -EINVAL;
	}

	if (FIELD_GET(~CS40L26_SUPPORTED_TRIGGER_TYPES, type) != 0) {
		LOG_INST_DBG(config->log, "invalid trigger type %u", type);
		return -EINVAL;
	}

	if (type == HAPTICS_TRIGGER_NONE) {
		playback = CS40L26_DISABLE_TRIGGER;
	} else {
		if (level > FIELD_GET(CS40L26_MASK_ATTENUATION, CS40L26_MASK_ATTENUATION)) {
			LOG_INST_DBG(config->log, "invalid level %u", level);
			return -EINVAL;
		}

		if (!cs40l26_valid_wavetable_source(dev, src, cfg)) {
			LOG_INST_DBG(config->log, "invalid wavetable selection");
			return -EINVAL;
		}

		playback = FIELD_PREP(CS40L26_MASK_ATTENUATION, level) | cfg->idx;

		switch ((int)src) {
		case HAPTICS_SOURCE_ROM:
			break;
		case CS40L26_SOURCE_BUZ:
			playback |= CS40L26_MASK_BUZ_BANK;
			break;
		default:
			LOG_INST_DBG(config->log, "invalid source %d for trigger effects", src);
			return -EINVAL;
		}
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->lock, CS40L26_T_WAIT);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for lock (%d)", ret);
		goto error_pm;
	}

	offset = cs40l26_trigger_offsets[config->trigger_mapping[trigger]];

	if (type == HAPTICS_TRIGGER_NONE || FIELD_GET(HAPTICS_TRIGGER_RISING, type) > 0) {
		ret = cs40l26_firmware_write_offset(dev, CS40L26_REG_GPIO_EVENT_BASE, playback,
						    offset);
		if (ret < 0) {
			goto error_mutex;
		}
	}

	if (type == HAPTICS_TRIGGER_NONE || FIELD_GET(HAPTICS_TRIGGER_FALLING, type) > 0) {
		offset += CS40L26_GPIO_EVENT_OFFSET;

		ret = cs40l26_firmware_write_offset(dev, CS40L26_REG_GPIO_EVENT_BASE, playback,
						    offset);
	}

error_mutex:
	(void)k_mutex_unlock(&data->lock);

error_pm:
	(void)pm_device_runtime_put(dev);

	return ret;
}

static int cs40l26_start_output(const struct device *const dev)
{
	__maybe_unused const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->lock, CS40L26_T_WAIT);
	if (ret < 0) {
		LOG_INST_DBG(config->log, "timed out waiting for lock (%d)", ret);
		goto error_pm;
	}

	ret = cs40l26_write_mailbox(dev, data->output);

	(void)k_mutex_unlock(&data->lock);

error_pm:
	(void)pm_device_runtime_put(dev);

	return ret;
}

static int cs40l26_stop_output(const struct device *const dev)
{
	struct cs40l26_data *const data = dev->data;
	int ret;

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = cs40l26_write_mailbox(data->dev, CS40L26_MBOX_PAUSE_PLAYBACK);

	(void)pm_device_runtime_put(dev);

	return ret;
}

static int cs40l26_trigger(const struct device *dev, const uint32_t trigger,
			   const enum haptics_trigger_type type)
{
	const struct cs40l26_config *const config = dev->config;
	int ret;

	if (!IS_ENABLED(CONFIG_HAPTICS_CS40L26_TRIGGER)) {
		return -ENOTSUP;
	}

	if (trigger >= config->num_triggers) {
		LOG_INST_DBG(config->log, "invalid trigger %u", trigger);
		return -EINVAL;
	}

	switch (type) {
	case HAPTICS_TRIGGER_RISING:
		ret = gpio_pin_set_raw(config->trigger_gpios[trigger].port,
				       config->trigger_gpios[trigger].pin, 1);
		break;
	case HAPTICS_TRIGGER_FALLING:
		ret = gpio_pin_set_raw(config->trigger_gpios[trigger].port,
				       config->trigger_gpios[trigger].pin, 0);
		break;
	default:
		LOG_INST_DBG(config->log, "invalid trigger type %u", type);
		return -EINVAL;
	}
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static DEVICE_API(haptics, cs40l26_driver_api) = {
	.calibrate = &cs40l26_calibrate,
	.monitor_get = &cs40l26_monitor_get,
	.monitor_set = &cs40l26_monitor_set,
	.register_error_callback = &cs40l26_register_error_callback,
	.select_source = &cs40l26_select_source,
	.set_level = &cs40l26_set_level,
	.set_trigger = &cs40l26_set_trigger,
	.start_output = &cs40l26_start_output,
	.stop_output = &cs40l26_stop_output,
	.trigger = &cs40l26_trigger,
};

static int cs40l26_pm_resume(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	int ret;

	ret = pm_device_runtime_get(cs40lxx_get_control_port(&config->io_bus));
	if (ret < 0) {
		LOG_INST_DBG_PM_DEVICE_RUNTIME_GET(config->log,
						   cs40lxx_get_control_port(&config->io_bus), ret);
		return ret;
	}

	ret = cs40l26_write_mailbox(dev, CS40L26_MBOX_PREVENT_HIBERNATION);
	if (ret < 0) {
		goto cleanup_control_port;
	}

	ret = cs40l26_firmware_poll(dev, CS40L26_REG_HALO_STATE, CS40L26_DSP_STANDBY, CS40L26_T_IW);
	if (ret >= 0) {
		LOG_INST_DBG(config->log, "disabling hibernation");
	}

cleanup_control_port:
	if (ret < 0) {
		LOG_INST_DBG(config->log, "failed to disable hibernation (%d)", ret);

		(void)pm_device_runtime_put(cs40lxx_get_control_port(&config->io_bus));
	}

	return ret;
}

__maybe_unused static int cs40l26_pm_suspend(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	int ret;

	ret = cs40l26_write_mailbox(dev, CS40L26_MBOX_ALLOW_HIBERNATION);
	if (ret < 0) {
		return ret;
	}

	LOG_INST_DBG(config->log, "allowing hibernation");

	(void)pm_device_runtime_put(cs40lxx_get_control_port(&config->io_bus));

	return 0;
}

__maybe_unused static int cs40l26_pm_turn_off(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret1 = 0, ret2 = 0;

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_RESET) && config->reset_gpio.port != NULL) {
		ret1 = pm_device_runtime_get(config->reset_gpio.port);
		if (ret1 < 0) {
			LOG_INST_DBG_PM_DEVICE_RUNTIME_GET(config->log, config->reset_gpio.port,
							   ret1);
			goto cleanup_interrupt;
		}

		ret1 = gpio_pin_set_dt(&config->reset_gpio, 1);
		if (ret1 >= 0 &&
		    gpio_pin_configure_dt(&config->reset_gpio, GPIO_DISCONNECTED) < 0) {
			ret1 = gpio_pin_configure_dt(&config->reset_gpio, GPIO_INPUT);
		}

		(void)pm_device_runtime_put(config->reset_gpio.port);
	}

cleanup_interrupt:
	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_INTERRUPT) && config->interrupt_gpio.port != NULL) {
		ret2 = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_DISABLE);
		if (ret2 >= 0) {
			ret2 = gpio_remove_callback_dt(&config->interrupt_gpio,
						       &data->interrupt_callback);
		}

		(void)pm_device_runtime_put(config->interrupt_gpio.port);
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_TRIGGER)) {
		for (int i = 0; i < config->num_triggers; i++) {
			(void)pm_device_runtime_put(config->trigger_gpios[i].port);
		}
	}

	if (ret1 < 0) {
		return ret1;
	}

	if (ret2 < 0) {
		return ret2;
	}

	return 0;
}

static int cs40l26_pm_turn_on(const struct device *const dev)
{
	const struct cs40l26_config *const config = dev->config;
	int i = 0, ret;

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_RESET) && config->reset_gpio.port != NULL) {
		ret = pm_device_runtime_get(config->reset_gpio.port);
		if (ret < 0) {
			LOG_INST_DBG_PM_DEVICE_RUNTIME_GET(config->log, config->reset_gpio.port,
							   ret);
			return ret;
		}
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_INTERRUPT) && config->interrupt_gpio.port != NULL) {
		ret = pm_device_runtime_get(config->interrupt_gpio.port);
		if (ret < 0) {
			LOG_INST_DBG_PM_DEVICE_RUNTIME_GET(config->log, config->interrupt_gpio.port,
							   ret);
			goto cleanup_reset;
		}
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_TRIGGER)) {
		for (i = 0; i < config->num_triggers; i++) {
			ret = pm_device_runtime_get(config->trigger_gpios[i].port);
			if (ret < 0) {
				LOG_INST_DBG_PM_DEVICE_RUNTIME_GET(
					config->log, config->trigger_gpios[i].port, ret);
				goto cleanup_triggers;
			}
		}
	}

	ret = pm_device_runtime_get(cs40lxx_get_control_port(&config->io_bus));
	if (ret < 0) {
		LOG_INST_DBG_PM_DEVICE_RUNTIME_GET(config->log,
						   cs40lxx_get_control_port(&config->io_bus), ret);
		goto cleanup_triggers;
	}

	ret = cs40l26_bringup(dev);
	if (ret < 0) {
		LOG_INST_ERR(config->log, "failed bringup (%d)", ret);
	}

	(void)pm_device_runtime_put(cs40lxx_get_control_port(&config->io_bus));

cleanup_triggers:
	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_TRIGGER) && ret < 0) {
		for (i--; i >= 0; i--) {
			(void)pm_device_runtime_put(config->trigger_gpios[i].port);
		}
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_INTERRUPT) && config->interrupt_gpio.port != NULL &&
	    ret < 0) {
		(void)pm_device_runtime_put(config->interrupt_gpio.port);
	}

cleanup_reset:
	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_RESET) && config->reset_gpio.port != NULL) {
		(void)pm_device_runtime_put(config->reset_gpio.port);
	}

	return ret;
}

static int cs40l26_pm_action(const struct device *dev, enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		return cs40l26_pm_resume(dev);
#if CONFIG_PM_DEVICE
	case PM_DEVICE_ACTION_SUSPEND:
		return cs40l26_pm_suspend(dev);
	case PM_DEVICE_ACTION_TURN_OFF:
		return cs40l26_pm_turn_off(dev);
#endif /* CONFIG_PM_DEVICE */
	case PM_DEVICE_ACTION_TURN_ON:
		return cs40l26_pm_turn_on(dev);
	default:
		return -ENOTSUP;
	}
}

static int cs40l26_init(const struct device *dev)
{
	const struct cs40l26_config *const config = dev->config;
	struct cs40l26_data *const data = dev->data;
	int ret;

	ret = k_mutex_init(&data->lock);
	if (ret < 0) {
		return ret;
	}

	if (!cs40lxx_is_bus_ready(&config->io_bus)) {
		LOG_INST_ERR_DEVICE_NOT_READY(config->log,
					      cs40lxx_get_control_port(&config->io_bus));
		return -ENODEV;
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_RESET) && config->reset_gpio.port != NULL &&
	    !gpio_is_ready_dt(&config->reset_gpio)) {
		LOG_INST_ERR_DEVICE_NOT_READY(config->log, config->reset_gpio.port);
		return -ENODEV;
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_INTERRUPT) && config->interrupt_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->interrupt_gpio)) {
			LOG_INST_ERR_DEVICE_NOT_READY(config->log, config->interrupt_gpio.port);
			return -ENODEV;
		}

		k_work_init_delayable(&data->interrupt_worker, cs40l26_interrupt_worker);

		if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_CALIBRATION)) {
			ret = k_sem_init(&data->calibration_semaphore, 0, 1);
			if (ret < 0) {
				return ret;
			}
		}
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_TRIGGER)) {
		for (int i = 0; i < config->num_triggers; i++) {
			if (!gpio_is_ready_dt(&config->trigger_gpios[i])) {
				LOG_INST_ERR_DEVICE_NOT_READY(config->log,
							      config->trigger_gpios[i].port);
				return -ENODEV;
			}
		}
	}

	if (IS_ENABLED(CONFIG_HAPTICS_CS40L26_FLASH) && config->flash != NULL &&
	    !device_is_ready(config->flash)) {
		LOG_INST_ERR_DEVICE_NOT_READY(config->log, config->flash);
		return -ENODEV;
	}

	return pm_device_driver_init(dev, cs40l26_pm_action);
}

__maybe_unused static int cs40l26_deinit(const struct device *dev)
{
	return pm_device_driver_deinit(dev, cs40l26_pm_action);
}

#define HAPTICS_CS40L26_VALID_TRIGGER(inst)                                                        \
	IS_EQ(DT_INST_NODE_HAS_PROP(inst, trigger_gpios),                                          \
	      DT_INST_NODE_HAS_PROP(inst, trigger_mapping))

#define HAPTICS_CS40L26_BUILD_ASSERTS(inst)                                                        \
	BUILD_ASSERT(HAPTICS_CS40L26_VALID_TRIGGER(inst),                                          \
		     "trigger_mapping is required if trigger_gpios is provided");                  \
	COND_CODE_1(UTIL_AND(HAPTICS_CS40L26_VALID_TRIGGER(inst),				   \
			DT_INST_NODE_HAS_PROP(inst, trigger_gpios)),				   \
		(BUILD_ASSERT(IS_EQ(DT_INST_PROP_LEN(inst, trigger_gpios),			   \
			DT_INST_PROP_LEN(inst, trigger_mapping)),				   \
			"length of trigger_mapping must equal length of trigger_gpios");),	   \
		(EMPTY)										   \
	)

#define HAPTICS_CS40L26_DATA(inst, name)                                                           \
	static struct cs40l26_data name##_data_##inst = {.dev = DEVICE_DT_INST_GET(inst),          \
							 .error_callback = NULL,                   \
							 .output = CS40L26_ROM_BANK_CMD}

#define HAPTICS_CS40L26_TRIGGER_GPIOS(inst)                                                        \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, trigger_gpios),					   \
		    ((struct gpio_dt_spec[]){DT_INST_FOREACH_PROP_ELEM_SEP(inst, trigger_gpios,	   \
									   GPIO_DT_SPEC_GET_BY_IDX,\
									   (,))}), (NULL))

#define HAPTICS_CS40L26_TRIGGER_MAPPING(inst)                                                      \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, trigger_mapping),				   \
		    ((int[])DT_INST_PROP(inst, trigger_mapping)), (NULL))

#define HAPTICS_CS40L26_BUS(inst)                                                                  \
	COND_CODE_1(DT_INST_ON_BUS(inst, i2c),	\
		(.io_bus.bus.i2c = I2C_DT_SPEC_INST_GET(inst), .io_bus.io = &cs40lxx_io_i2c,),	   \
		(.io_bus.bus.spi = SPI_DT_SPEC_INST_GET(inst, SPI_OP_MODE_CONTROLLER),		   \
			.io_bus.io = &cs40lxx_io_spi,))

#define HAPTICS_CS40L26_FLASH_DEVICE(inst)                                                         \
	DEVICE_DT_GET_OR_NULL(DT_MTD_FROM_FIXED_PARTITION(DT_INST_PHANDLE(inst, flash_storage)))

#define HAPTICS_CS40L26_FLASH_OFFSET(inst)                                                         \
	PARTITION_NODE_OFFSET(DT_INST_PHANDLE(inst, flash_storage)) +                              \
		DT_INST_PROP_OR(inst, flash_offset, 0)

#define HAPTICS_CS40L26_FLASH(inst)                                                                \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, flash_storage),	\
		(COND_CODE_1(DT_FIXED_PARTITION_EXISTS(DT_INST_PHANDLE(inst, flash_storage)),	   \
			(.flash = HAPTICS_CS40L26_FLASH_DEVICE(inst),				   \
			 .flash_offset = HAPTICS_CS40L26_FLASH_OFFSET(inst),),			   \
			(.flash = DEVICE_DT_GET(DT_INST_PHANDLE(inst, flash_storage)),		   \
			 .flash_offset = DT_INST_PROP_OR(inst, flash_offset, 0),))),		   \
		(.flash = NULL, .flash_offset = 0,))

#define HAPTICS_CS40L26_CONFIG(inst, name, id)                                                     \
	static const struct cs40l26_config name##_config_##inst = {                                \
		.dev = DEVICE_DT_INST_GET(inst),                                                   \
		.dev_id = id,                                                                      \
		.reset_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, reset_gpios, {0}),                    \
		.interrupt_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, int_gpios, {0}),                  \
		.trigger_gpios = HAPTICS_CS40L26_TRIGGER_GPIOS(inst),                              \
		.trigger_mapping = HAPTICS_CS40L26_TRIGGER_MAPPING(inst),                          \
		.num_triggers = DT_INST_PROP_LEN_OR(inst, trigger_gpios, 0),                       \
		LOG_INSTANCE_PTR_INIT(log, DT_NODE_FULL_NAME_TOKEN(DT_DRV_INST(inst)), inst)       \
			HAPTICS_CS40L26_BUS(inst) HAPTICS_CS40L26_FLASH(inst)}

#define HAPTICS_CS40L26_INIT(inst, name)                                                           \
	COND_CODE_1(CONFIG_PM_DEVICE,								   \
		(DEVICE_DT_INST_DEINIT_DEFINE(inst, cs40l26_init, cs40l26_deinit,		   \
			PM_DEVICE_DT_INST_GET(inst), &name##_data_##inst, &name##_config_##inst,   \
			POST_KERNEL, CONFIG_HAPTICS_INIT_PRIORITY, &cs40l26_driver_api)),	   \
		(DEVICE_DT_INST_DEFINE(inst, cs40l26_init, PM_DEVICE_DT_INST_GET(inst),		   \
			&name##_data_##inst, &name##_config_##inst, POST_KERNEL,		   \
			CONFIG_HAPTICS_INIT_PRIORITY, &cs40l26_driver_api)))

#define HAPTICS_CS40L26_DEFINE(inst, name, id)                                                     \
	HAPTICS_CS40L26_BUILD_ASSERTS(inst)							   \
	LOG_INSTANCE_REGISTER(DT_NODE_FULL_NAME_TOKEN(DT_DRV_INST(inst)), inst,                    \
			      CONFIG_HAPTICS_LOG_LEVEL);                                           \
	HAPTICS_CS40L26_CONFIG(inst, name, id);                                                    \
	HAPTICS_CS40L26_DATA(inst, name);                                                          \
	PM_DEVICE_DT_INST_DEFINE(inst, cs40l26_pm_action);                                         \
	HAPTICS_CS40L26_INIT(inst, name);

#define DT_DRV_COMPAT cirrus_cs40l26
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
DT_INST_FOREACH_STATUS_OKAY_VARGS(HAPTICS_CS40L26_DEFINE, cs40l26, CS40L26_DEVID_A1)
#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT cirrus_cs40l27
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
DT_INST_FOREACH_STATUS_OKAY_VARGS(HAPTICS_CS40L26_DEFINE, cs40l27, CS40L27_DEVID_B2)
#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
#undef DT_DRV_COMPAT
