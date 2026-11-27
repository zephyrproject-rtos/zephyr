/*
 * Copyright (c) 2016 Freescale Semiconductor, Inc.
 * Copyright (c) 2019, 2022 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_lpc_i2c

#include <errno.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/clock_control.h>
#include <fsl_i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>

#ifdef CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY
#include "i2c_bitbang.h"
#include <zephyr/drivers/gpio.h>
#endif /* CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY */

#include <zephyr/logging/log.h>
#include <zephyr/irq.h>
LOG_MODULE_REGISTER(mcux_flexcomm);

#include "i2c-priv.h"

#include <zephyr/pm/device.h>
#include <zephyr/pm/policy.h>

#define I2C_TRANSFER_TIMEOUT_MSEC                                                                  \
	COND_CODE_0(CONFIG_I2C_NXP_TRANSFER_TIMEOUT, (K_FOREVER),                                  \
		    (K_MSEC(CONFIG_I2C_NXP_TRANSFER_TIMEOUT)))

#define MCUX_FLEXCOMM_MAX_TARGETS 4

#ifdef CONFIG_I2C_TARGET
/*
 * Disabling the target function while another controller is on the bus can
 * make the instance lose track of that transaction, so that its controller
 * then starts into it. The target is only disabled while it is idle and the
 * monitor function sees no bus activity.
 */
#define MCUX_FLEXCOMM_TARGET_BUSY                                                                  \
	(I2C_STAT_SLVSEL_MASK | I2C_STAT_SLVPENDING_MASK | I2C_STAT_MONACTIVE_MASK)
#endif

struct mcux_flexcomm_config {
	I2C_Type *base;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	void (*irq_config_func)(const struct device *dev);
	uint32_t bitrate;
	const struct pinctrl_dev_config *pincfg;
	const struct reset_dt_spec reset;
#ifdef CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY
	struct gpio_dt_spec scl;
	struct gpio_dt_spec sda;
	bool recover_bus_on_init;
#endif /* CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY */
};

#ifdef CONFIG_I2C_TARGET
struct mcux_flexcomm_target_data {
	struct i2c_target_config *target_cfg;
	bool target_attached;
	bool first_read;
	bool first_write;
	bool is_write;
};
#endif

struct mcux_flexcomm_data {
	i2c_master_handle_t handle;
	struct k_sem device_sync_sem;
	struct k_sem lock;
	status_t callback_status;
#ifdef CONFIG_I2C_TARGET
	uint8_t nr_targets_attached;
	/* Keeps the ISR out between a target status check and the change relying on it */
	struct k_spinlock target_lock;
	i2c_slave_config_t i2c_cfg;
	i2c_slave_handle_t target_handle;
	struct mcux_flexcomm_target_data target_data[MCUX_FLEXCOMM_MAX_TARGETS];
	uint8_t target_rx_byte;
	uint8_t target_tx_byte;
#endif
};

static int mcux_flexcomm_configure(const struct device *dev,
				   uint32_t dev_config_raw)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_flexcomm_config *config = dev->config;
	struct mcux_flexcomm_data *data = dev->data;
	I2C_Type *base = config->base;
	uint32_t clock_freq;
	uint32_t baudrate;

	if (!(I2C_MODE_CONTROLLER & dev_config_raw)) {
		return -EINVAL;
	}

	if (I2C_ADDR_10_BITS & dev_config_raw) {
		return -EINVAL;
	}

	switch (I2C_SPEED_GET(dev_config_raw)) {
	case I2C_SPEED_STANDARD:
		baudrate = KHZ(100);
		break;
	case I2C_SPEED_FAST:
		baudrate = KHZ(400);
		break;
	case I2C_SPEED_FAST_PLUS:
		baudrate = MHZ(1);
		break;
	default:
		return -EINVAL;
	}

	/* Get the clock frequency */
	if (clock_control_get_rate(config->clock_dev, config->clock_subsys,
				   &clock_freq)) {
		return -EINVAL;
	}

	k_sem_take(&data->lock, K_FOREVER);
	I2C_MasterSetBaudRate(base, baudrate, clock_freq);
	k_sem_give(&data->lock);

	return 0;
}

static void mcux_flexcomm_controller_transfer_callback(I2C_Type *base,
						       i2c_master_handle_t *handle,
						       status_t status,
						       void *userData)
{
	struct mcux_flexcomm_data *data = userData;

	ARG_UNUSED(handle);
	ARG_UNUSED(base);

	data->callback_status = status;
	k_sem_give(&data->device_sync_sem);
}

static uint32_t mcux_flexcomm_convert_flags(int msg_flags)
{
	uint32_t flags = 0U;

	if (!(msg_flags & I2C_MSG_STOP)) {
		flags |= kI2C_TransferNoStopFlag;
	}

	if (msg_flags & I2C_MSG_RESTART) {
		flags |= kI2C_TransferRepeatedStartFlag;
	}

	return flags;
}

static int mcux_flexcomm_status_to_errno(status_t status)
{
	switch (status) {
	case kStatus_Success:
		return 0;
	case kStatus_I2C_Addr_Nak:
		return -ENXIO;
	case kStatus_I2C_ArbitrationLost:
		return -EAGAIN;
	case kStatus_I2C_StartStopError:
	case kStatus_I2C_BitError:
		return -EPROTO;
	case kStatus_I2C_Timeout:
	case kStatus_I2C_EventTimeout:
	case kStatus_I2C_SclLowTimeout:
		return -ETIMEDOUT;
	case kStatus_I2C_Busy:
		return -EBUSY;
	default:
		return -EIO;
	}
}

static int mcux_flexcomm_transfer(const struct device *dev,
				  struct i2c_msg *msgs,
				  uint8_t num_msgs, uint16_t addr)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_flexcomm_config *config = dev->config;
	struct mcux_flexcomm_data *data = dev->data;
	I2C_Type *base = config->base;
	i2c_master_transfer_t transfer;
	status_t status;
	int ret = 0;

	k_sem_take(&data->lock, K_FOREVER);

#if defined(CONFIG_I2C_TARGET)
	/*
	 * I2C_MasterTransferNonBlocking() disables the target function, which
	 * resets a target transaction in progress. Disable it here only while
	 * the target and the bus are idle, without the ISR running in between.
	 */
	if (data->nr_targets_attached > 0) {
		k_spinlock_key_t key = k_spin_lock(&data->target_lock);

		if ((base->STAT & MCUX_FLEXCOMM_TARGET_BUSY) != 0U) {
			k_spin_unlock(&data->target_lock, key);
			k_sem_give(&data->lock);
			return -EBUSY;
		}

		I2C_SlaveEnable(base, false);
		k_spin_unlock(&data->target_lock, key);
	}
#endif

	pm_policy_device_power_lock_get(dev);

	/* Iterate over all the messages */
	for (int i = 0; i < num_msgs; i++) {
		if (I2C_MSG_ADDR_10_BITS & msgs->flags) {
			ret = -ENOTSUP;
			break;
		}

		/* Initialize the transfer descriptor */
		transfer.flags = mcux_flexcomm_convert_flags(msgs->flags);

		/* Prevent the controller to send a start condition between
		 * messages, except if explicitly requested.
		 */
		if (i != 0 && !(msgs->flags & I2C_MSG_RESTART)) {
			transfer.flags |= kI2C_TransferNoStartFlag;
		}

		transfer.slaveAddress = addr;
		transfer.direction = (msgs->flags & I2C_MSG_READ)
			? kI2C_Read : kI2C_Write;
		transfer.subaddress = 0;
		transfer.subaddressSize = 0;
		transfer.data = msgs->buf;
		transfer.dataSize = msgs->len;

		k_sem_reset(&data->device_sync_sem);

		/* Start the transfer */
		status = I2C_MasterTransferNonBlocking(base,
				&data->handle, &transfer);

		/* Return an error if the transfer didn't start successfully
		 * e.g., if the bus was busy
		 */
		ret = mcux_flexcomm_status_to_errno(status);
		if (ret != 0) {
			I2C_MasterTransferAbort(base, &data->handle);
			break;
		}

		/* Wait for the transfer to complete */
		if (k_sem_take(&data->device_sync_sem, I2C_TRANSFER_TIMEOUT_MSEC) != 0) {
			I2C_MasterTransferAbort(base, &data->handle);
			ret = -ETIMEDOUT;
			break;
		}

		/* Return an error if the transfer didn't complete
		 * successfully. e.g., nak, timeout, lost arbitration
		 */
		ret = mcux_flexcomm_status_to_errno(data->callback_status);
		if (ret != 0) {
			I2C_MasterTransferAbort(base, &data->handle);
			break;
		}

		/* Move to the next message */
		msgs++;
	}

#if defined(CONFIG_I2C_TARGET)
	/* Re-enable the target disabled for the transfer */
	if (data->nr_targets_attached > 0) {
		I2C_SlaveEnable(base, true);
	}
#endif

	pm_policy_device_power_lock_put(dev);

	k_sem_give(&data->lock);

	return ret;
}

#if CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY
static void mcux_flexcomm_bitbang_set_scl(void *io_context, int state)
{
	const struct mcux_flexcomm_config *config = io_context;

	gpio_pin_set_dt(&config->scl, state);
}

static void mcux_flexcomm_bitbang_set_sda(void *io_context, int state)
{
	const struct mcux_flexcomm_config *config = io_context;

	gpio_pin_set_dt(&config->sda, state);
}

static int mcux_flexcomm_bitbang_get_sda(void *io_context)
{
	const struct mcux_flexcomm_config *config = io_context;

	return gpio_pin_get_dt(&config->sda) == 0 ? 0 : 1;
}

static int mcux_flexcomm_recover_bus(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_flexcomm_config *config = dev->config;
	struct mcux_flexcomm_data *data = dev->data;
	struct i2c_bitbang bitbang_ctx;
	struct i2c_bitbang_io bitbang_io = {
		.set_scl = mcux_flexcomm_bitbang_set_scl,
		.set_sda = mcux_flexcomm_bitbang_set_sda,
		.get_sda = mcux_flexcomm_bitbang_get_sda,
	};
	uint32_t bitrate_cfg;
	int error = 0;
	I2C_Type *base = config->base;

	if (!gpio_is_ready_dt(&config->scl)) {
		LOG_ERR("SCL GPIO device not ready");
		return -EIO;
	}

	if (!gpio_is_ready_dt(&config->sda)) {
		LOG_ERR("SDA GPIO device not ready");
		return -EIO;
	}

	/* If a glitch on the bus looks like a start condition, the i2c block will be stuck
	 * waiting forever for a stop. This resets the I2C block to clear this condition before
	 * the bitbang recovery procedure which should clear any other devices on the bus.
	 */
	I2C_MasterEnable(base, false);
	I2C_MasterEnable(base, true);

	k_sem_take(&data->lock, K_FOREVER);

	error = gpio_pin_configure_dt(&config->scl, GPIO_OUTPUT_HIGH);
	if (error != 0) {
		LOG_ERR("failed to configure SCL GPIO (err %d)", error);
		goto restore;
	}

	error = gpio_pin_configure_dt(&config->sda, GPIO_OUTPUT_HIGH);
	if (error != 0) {
		LOG_ERR("failed to configure SDA GPIO (err %d)", error);
		goto restore;
	}

	i2c_bitbang_init(&bitbang_ctx, &bitbang_io, (void *)config);

	bitrate_cfg = i2c_map_dt_bitrate(config->bitrate) | I2C_MODE_CONTROLLER;
	error = i2c_bitbang_configure(&bitbang_ctx, bitrate_cfg);
	if (error != 0) {
		LOG_ERR("failed to configure I2C bitbang (err %d)", error);
		goto restore;
	}

	error = i2c_bitbang_recover_bus(&bitbang_ctx);
	if (error != 0) {
		LOG_ERR("failed to recover bus (err %d)", error);
		goto restore;
	}

restore:
	(void)pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);

	k_sem_give(&data->lock);

	return error;
}
#endif /* CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY */

#if defined(CONFIG_I2C_TARGET)

static struct mcux_flexcomm_target_data *mcux_flexcomm_find_free_target(
		struct mcux_flexcomm_data *data)
{
	struct mcux_flexcomm_target_data *target;
	int i;

	for (i = 0; i < ARRAY_SIZE(data->target_data); i++) {
		target = &data->target_data[i];
		if (!target->target_attached) {
			return target;
		}
	}
	return NULL;
}

static struct mcux_flexcomm_target_data *mcux_flexcomm_find_target_by_address(
		struct mcux_flexcomm_data *data, uint16_t address)
{
	struct mcux_flexcomm_target_data *target;
	int i;

	for (i = 0; i < ARRAY_SIZE(data->target_data); i++) {
		target = &data->target_data[i];
		if (target->target_attached && target->target_cfg->address == address) {
			return target;
		}
	}
	return NULL;
}

static int mcux_flexcomm_setup_i2c_config_address(struct mcux_flexcomm_data *data,
		struct mcux_flexcomm_target_data *target, bool disabled)
{
	i2c_slave_address_t *addr;
	int idx = -1;
	int i;

	for (i = 0; i < ARRAY_SIZE(data->target_data); i++) {
		if (data->target_data[i].target_attached && &data->target_data[i] == target) {
			idx = i;
			break;
		}
	}

	if (idx < 0) {
		return -ENODEV;
	}

	/* This could be just shifting a pointer in the i2c_cfg struct */
	/* However would be less readable and error prone if the struct changes */
	switch (idx) {
	case 0:
		addr = &data->i2c_cfg.address0;
		break;
	case 1:
		addr = &data->i2c_cfg.address1;
		break;
	case 2:
		addr = &data->i2c_cfg.address2;
		break;
	case 3:
		addr = &data->i2c_cfg.address3;
		break;
	default:
		return -1;
	}

	addr->address = target->target_cfg->address;
	addr->addressDisable = disabled;

	return 0;
}

static void i2c_target_transfer_callback(I2C_Type *base,
		volatile i2c_slave_transfer_t *transfer, void *userData)
{
	/* Convert 8-bit received address to 7-bit address */
	uint8_t address = transfer->receivedAddress >> 1;
	struct mcux_flexcomm_data *data = userData;
	struct mcux_flexcomm_target_data *target;
	const struct i2c_target_callbacks *target_cb;

	ARG_UNUSED(base);

	target = mcux_flexcomm_find_target_by_address(data, address);
	if (!target) {
		LOG_ERR("No target found for address: 0x%x", address);
		return;
	}

	target_cb = target->target_cfg->callbacks;

	switch (transfer->event) {
	case kI2C_SlaveTransmitEvent:
		/* request to provide data to transmit */
		if (target->first_read && target_cb->read_requested) {
			target->first_read = false;
			target_cb->read_requested(target->target_cfg, &data->target_tx_byte);
		} else if (target_cb->read_processed) {
			target_cb->read_processed(target->target_cfg, &data->target_tx_byte);
		}

		transfer->txData = &data->target_tx_byte;
		transfer->txSize = 1;
		break;

	case kI2C_SlaveReceiveEvent:
		/* request to provide a buffer in which to place received data */
		if (target->first_write && target_cb->write_requested) {
			target_cb->write_requested(target->target_cfg);
			target->first_write = false;
		}

		transfer->rxData = &data->target_rx_byte;
		transfer->rxSize = 1;
		target->is_write = true;
		break;

	case kI2C_SlaveCompletionEvent:
		/* called after every transferred byte */
		if (target->is_write && target_cb->write_received) {
			target_cb->write_received(target->target_cfg, data->target_rx_byte);
			target->is_write = false;
		}
		break;

	case kI2C_SlaveDeselectedEvent:
		if (target_cb->stop) {
			target_cb->stop(target->target_cfg);
		}

		target->first_read = true;
		target->first_write = true;
		break;

	default:
		LOG_INF("Unhandled event: %d", transfer->event);
		break;
	}
}

static void mcux_flexcomm_set_target_addresses(I2C_Type *base, const i2c_slave_config_t *cfg)
{
	I2C_SlaveSetAddress(base, kI2C_SlaveAddressRegister0, cfg->address0.address,
			    cfg->address0.addressDisable);
	I2C_SlaveSetAddress(base, kI2C_SlaveAddressRegister1, cfg->address1.address,
			    cfg->address1.addressDisable);
	I2C_SlaveSetAddress(base, kI2C_SlaveAddressRegister2, cfg->address2.address,
			    cfg->address2.addressDisable);
	I2C_SlaveSetAddress(base, kI2C_SlaveAddressRegister3, cfg->address3.address,
			    cfg->address3.addressDisable);
}

/*
 * Starts the target function without resetting the FlexComm, so that the
 * controller keeps its configuration.
 */
static int mcux_flexcomm_start_target(const struct device *dev)
{
	const struct mcux_flexcomm_config *config = dev->config;
	struct mcux_flexcomm_data *data = dev->data;
	I2C_Type *base = config->base;
	bool controller_enabled = (base->CFG & I2C_CFG_MSTEN_MASK) != 0U;
	status_t status;

	I2C_SlaveTransferCreateHandle(base, &data->target_handle, i2c_target_transfer_callback,
				      data);
	/* Disables the controller function */
	status = I2C_SlaveTransferNonBlocking(base, &data->target_handle,
					      kI2C_SlaveCompletionEvent | kI2C_SlaveTransmitEvent |
					      kI2C_SlaveReceiveEvent | kI2C_SlaveDeselectedEvent);
	if (controller_enabled) {
		I2C_MasterEnable(base, true);
	}

	/* Without MONCLKSTR, the monitor function only observes the bus */
	base->CFG = (base->CFG & I2C_CFG_MASK) | I2C_CFG_MONEN_MASK;

	if (status != kStatus_Success) {
		I2C_SlaveTransferAbort(base, &data->target_handle);
		return -EIO;
	}

	return 0;
}

int mcux_flexcomm_target_register(const struct device *dev,
			     struct i2c_target_config *target_config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_flexcomm_config *config = dev->config;
	struct mcux_flexcomm_data *data = dev->data;
	struct mcux_flexcomm_target_data *target;
	k_spinlock_key_t key;
	int ret = 0;

	if (!target_config) {
		return -EINVAL;
	}

	k_sem_take(&data->lock, K_FOREVER);

	target = mcux_flexcomm_find_free_target(data);
	if (!target) {
		ret = -EBUSY;
		goto out;
	}

	key = k_spin_lock(&data->target_lock);
	target->target_cfg = target_config;
	target->target_attached = true;
	target->first_read = true;
	target->first_write = true;
	k_spin_unlock(&data->target_lock, key);

	if (data->nr_targets_attached == 0) {
		I2C_SlaveGetDefaultConfig(&data->i2c_cfg);
	}

	if (mcux_flexcomm_setup_i2c_config_address(data, target, false) < 0) {
		target->target_attached = false;
		ret = -EINVAL;
		goto out;
	}

	mcux_flexcomm_set_target_addresses(config->base, &data->i2c_cfg);

	if (data->nr_targets_attached == 0) {
		ret = mcux_flexcomm_start_target(dev);
		if (ret != 0) {
			target->target_attached = false;
			goto out;
		}

		pm_device_busy_set(dev);
		pm_policy_device_power_lock_get(dev);
	}

	data->nr_targets_attached++;

out:
	k_sem_give(&data->lock);
	return ret;
}

int mcux_flexcomm_target_unregister(const struct device *dev,
			       struct i2c_target_config *target_config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_flexcomm_config *config = dev->config;
	struct mcux_flexcomm_data *data = dev->data;
	struct mcux_flexcomm_target_data *target;
	I2C_Type *base = config->base;
	k_spinlock_key_t key;
	int ret = 0;

	k_sem_take(&data->lock, K_FOREVER);

	target = mcux_flexcomm_find_target_by_address(data, target_config->address);
	if (!target || !target->target_attached) {
		ret = -EINVAL;
		goto out;
	}

	key = k_spin_lock(&data->target_lock);

	/* The HAL stalls the bus on a data byte for an unregistered target */
	if ((base->STAT & MCUX_FLEXCOMM_TARGET_BUSY) != 0U) {
		ret = -EBUSY;
		goto unlock;
	}

	if (mcux_flexcomm_setup_i2c_config_address(data, target, true) < 0) {
		ret = -EINVAL;
		goto unlock;
	}

	if (data->nr_targets_attached > 1) {
		mcux_flexcomm_set_target_addresses(base, &data->i2c_cfg);
	} else {
		/* Also disables the target interrupts */
		I2C_SlaveTransferAbort(base, &data->target_handle);
		pm_policy_device_power_lock_put(dev);
		pm_device_busy_clear(dev);
	}

	target->target_attached = false;
	target->target_cfg = NULL;

	data->nr_targets_attached--;

unlock:
	k_spin_unlock(&data->target_lock, key);
out:
	k_sem_give(&data->lock);
	return ret;
}
#endif

static void mcux_flexcomm_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_flexcomm_config *config = dev->config;
	struct mcux_flexcomm_data *data = dev->data;
	I2C_Type *base = config->base;

#if defined(CONFIG_I2C_TARGET)
	uint32_t int_stat = base->INTSTAT;

	if ((int_stat & (I2C_INTSTAT_SLVPENDING_MASK | I2C_INTSTAT_SLVDESEL_MASK)) != 0U) {
		I2C_SlaveTransferHandleIRQ(base, &data->target_handle);
	}

	if ((int_stat & (I2C_INTSTAT_MSTPENDING_MASK | I2C_INTSTAT_MSTARBLOSS_MASK |
			 I2C_INTSTAT_MSTSTSTPERR_MASK | I2C_INTSTAT_EVENTTIMEOUT_MASK |
			 I2C_INTSTAT_SCLTIMEOUT_MASK)) == 0U) {
		return;
	}
#endif

	I2C_MasterTransferHandleIRQ(base, &data->handle);
}

static int mcux_flexcomm_init_common(const struct device *dev)
{
	const struct mcux_flexcomm_config *config = dev->config;
	struct mcux_flexcomm_data *data = dev->data;
	I2C_Type *base = config->base;
	uint32_t clock_freq, bitrate_cfg;
	i2c_master_config_t controller_config;
	int error;

	if (!device_is_ready(config->reset.dev)) {
		LOG_ERR("Reset device not ready");
		return -ENODEV;
	}

	error = reset_line_toggle(config->reset.dev, config->reset.id);
	if (error) {
		return error;
	}

	error = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
	if (error) {
		return error;
	}

#ifdef CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY
	if (config->recover_bus_on_init) {
		error = mcux_flexcomm_recover_bus(dev);
		if (error != 0) {
			return error;
		}
	}
#endif /* CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY */

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	/* Get the clock frequency */
	if (clock_control_get_rate(config->clock_dev, config->clock_subsys,
				   &clock_freq)) {
		return -EINVAL;
	}

	I2C_MasterGetDefaultConfig(&controller_config);
	controller_config.enableMaster = false;
	I2C_MasterInit(base, &controller_config, clock_freq);
	I2C_MasterTransferCreateHandle(base, &data->handle,
				       mcux_flexcomm_controller_transfer_callback,
				       data);

	bitrate_cfg = i2c_map_dt_bitrate(config->bitrate);

	error = mcux_flexcomm_configure(dev, I2C_MODE_CONTROLLER | bitrate_cfg);
	if (error) {
		return error;
	}

	config->irq_config_func(dev);

	return 0;
}

static int i2c_mcux_flexcomm_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct mcux_flexcomm_config *config = dev->config;
	int error;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		error = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
		if (error < 0 && error != -ENOENT) {
			return error;
		}
		I2C_MasterEnable(config->base, true);
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		I2C_MasterEnable(config->base, false);
		error = pinctrl_apply_state(config->pincfg, PINCTRL_STATE_SLEEP);
		if (error < 0 && error != -ENOENT) {
			return error;
		}
		break;
	case PM_DEVICE_ACTION_TURN_OFF:
		return 0;
	case PM_DEVICE_ACTION_TURN_ON:
		mcux_flexcomm_init_common(dev);
		return 0;
	default:
		return -ENOTSUP;
	}
	return 0;
}

static int mcux_flexcomm_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct mcux_flexcomm_data *data = dev->data;

	k_sem_init(&data->lock, 1, 1);
	k_sem_init(&data->device_sync_sem, 0, K_SEM_MAX_LIMIT);

	/* Rest of the init is done from the PM_DEVICE_TURN_ON action
	 * which is invoked by pm_device_driver_init().
	 */
	return pm_device_driver_init(dev, i2c_mcux_flexcomm_pm_action);
}

static DEVICE_API(i2c, mcux_flexcomm_driver_api) = {
	.configure = mcux_flexcomm_configure,
	.transfer = mcux_flexcomm_transfer,
#if CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY
	.recover_bus = mcux_flexcomm_recover_bus,
#endif /* CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY */
#if defined(CONFIG_I2C_TARGET)
	.target_register = mcux_flexcomm_target_register,
	.target_unregister = mcux_flexcomm_target_unregister,
#endif
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
};

#if CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY
#define I2C_MCUX_FLEXCOMM_SCL_INIT(n) .scl = GPIO_DT_SPEC_INST_GET_OR(n, scl_gpios, {0}),
#define I2C_MCUX_FLEXCOMM_SDA_INIT(n) .sda = GPIO_DT_SPEC_INST_GET_OR(n, sda_gpios, {0}),
#define I2C_MCUX_FLEXCOMM_RECOVER_BUS_ON_INIT(n) \
	.recover_bus_on_init = DT_INST_PROP(n, recover_bus_on_init),
#define I2C_MCUX_FLEXCOMM_RECOVER_CHECK(n)					\
	BUILD_ASSERT(!DT_INST_PROP(n, recover_bus_on_init) ||			\
		     (DT_INST_NODE_HAS_PROP(n, scl_gpios) &&			\
		      DT_INST_NODE_HAS_PROP(n, sda_gpios)),			\
		     "I2C node " DT_NODE_FULL_NAME(DT_DRV_INST(n))		\
		     " has recover-bus-on-init but is missing scl-gpios or sda-gpios");
#else
#define I2C_MCUX_FLEXCOMM_SCL_INIT(n)
#define I2C_MCUX_FLEXCOMM_SDA_INIT(n)
#define I2C_MCUX_FLEXCOMM_RECOVER_BUS_ON_INIT(n)
#define I2C_MCUX_FLEXCOMM_RECOVER_CHECK(n)
#endif /* CONFIG_I2C_MCUX_FLEXCOMM_BUS_RECOVERY */

#define I2C_MCUX_FLEXCOMM_DEVICE(id)					\
	PINCTRL_DT_INST_DEFINE(id);					\
	I2C_MCUX_FLEXCOMM_RECOVER_CHECK(id)				\
	static void mcux_flexcomm_config_func_##id(const struct device *dev); \
	static const struct mcux_flexcomm_config mcux_flexcomm_config_##id = {	\
		.base = (I2C_Type *) DT_INST_REG_ADDR(id),		\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(id)),	\
		.clock_subsys = (clock_control_subsys_t)COND_CODE_1(	\
			DT_PHA_HAS_CELL(DT_DRV_INST(id), clocks, name),	\
			(DT_INST_CLOCKS_CELL(id, name)), (0U)),		\
		.irq_config_func = mcux_flexcomm_config_func_##id,	\
		.bitrate = DT_INST_PROP(id, clock_frequency),		\
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(id),		\
		I2C_MCUX_FLEXCOMM_SCL_INIT(id)				\
		I2C_MCUX_FLEXCOMM_SDA_INIT(id)				\
		I2C_MCUX_FLEXCOMM_RECOVER_BUS_ON_INIT(id)		\
		.reset = RESET_DT_SPEC_INST_GET(id),			\
	};								\
	static struct mcux_flexcomm_data mcux_flexcomm_data_##id;	\
	PM_DEVICE_DT_INST_DEFINE(id, i2c_mcux_flexcomm_pm_action);	\
	I2C_DEVICE_DT_INST_DEFINE(id,					\
			    mcux_flexcomm_init,				\
			    PM_DEVICE_DT_INST_GET(id),			\
			    &mcux_flexcomm_data_##id,			\
			    &mcux_flexcomm_config_##id,			\
			    POST_KERNEL,				\
			    CONFIG_I2C_INIT_PRIORITY,			\
			    &mcux_flexcomm_driver_api);			\
	static void mcux_flexcomm_config_func_##id(const struct device *dev) \
	{								\
		IRQ_CONNECT(DT_INST_IRQN(id),				\
			    DT_INST_IRQ(id, priority),			\
			    mcux_flexcomm_isr,				\
			    DEVICE_DT_INST_GET(id),			\
			    0);						\
		irq_enable(DT_INST_IRQN(id));				\
	}								\

DT_INST_FOREACH_STATUS_OKAY(I2C_MCUX_FLEXCOMM_DEVICE)
