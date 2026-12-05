/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_LORA_NATIVE_COMMON_LORA_LR_HAL_H_
#define ZEPHYR_DRIVERS_LORA_NATIVE_COMMON_LORA_LR_HAL_H_

#include <zephyr/device.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/gpio.h>

#include "lora_radio.h"

/* Produce Opcode sequence for use in SPI array */
#define LORA_LR_OPCODE(_op)			((_op) >> 8), ((_op) & 0xff)

#define LORA_LR_NOT_API_ERR(_err)		(-(int)(0x40000000 | (_err)))

/* The following data is the same on both generations */
#define LORA_LR_CMD_GET_STATUS			0x0100U

/* Status Stat1 (SDO byte 0 on all commands) */
#define LORA_LR_STAT1_HAS_IRQ			BIT(0)
#define LORA_LR_STAT1_CMD_MSK			GENMASK(3, 1)
#define LORA_LR_STAT1_CMD_OFF			1U
#define LORA_LR_STAT1_CMD_FAIL			0x0U
#define LORA_LR_STAT1_CMD_PERR			0x1U
#define LORA_LR_STAT1_CMD_OK			0x2U
#define LORA_LR_STAT1_CMD_DAT			0x3U

#define LORA_LR_STAT1_CMD_GET(_v)		\
	(((_v) & LORA_LR_STAT1_CMD_MSK) >> LORA_LR_STAT1_CMD_OFF)

#define LORA_LR_MAX_PAYLOAD_LEN			255

/* But the following is not */
#define LR20XX_CMD_READ_FIFO			0x0001U
#define LR20XX_CMD_WRITE_FIFO			0x0002U
#define LR20XX_CMD_SET_SLEEP			0x0127U
#define LR20XX_MAX_FIFO_SIZE			1024

#define LR11XX_CMD_SET_SLEEP			0x011bU
#define LR11XX_CMD_WRITE_BUFFER			0x0109U
#define LR11XX_CMD_READ_BUFFER			0x010aU

enum lora_lr_generation {
	LORA_GEN_INVALID = 0,
	LORA_GEN_3 = 0x1,
	LORA_GEN_4 = 0x2,
};

struct lora_lr_hal_config {
	enum lora_lr_generation generation;
	struct spi_dt_spec spi;
#ifdef CONFIG_LORA_LR20XX_NATIVE
	/* Duplicate wake SPI for CS-based wake on LR20xx */
	struct spi_dt_spec spi_wake;
#endif
	struct gpio_dt_spec reset;
	struct gpio_dt_spec busy;
	struct gpio_dt_spec irq;
};

struct lora_lr_hal_data {
	struct gpio_callback irq_cb;
	void (*irq_callback)(const struct device *dev);
	const struct device *dev;
};

struct lora_lr_hal_config_parent {
	struct lora_radio_config common;
	struct lora_lr_hal_config hal;
};

struct lora_lr_hal_data_parent {
	struct lora_radio_data common;
	struct lora_lr_hal_data hal;
};

int lora_lr_init(const struct device *dev);

int lora_lr_reset(const struct device *dev);

int lora_lr_wait_busy(const struct device *dev, uint32_t timeout_ms);

bool lora_lr_is_busy(const struct device *dev);

int lora_lr_write_cmd(const struct device *dev, uint16_t opcode,
			 const uint8_t *data, size_t len);

int lora_lr_read_cmd(const struct device *dev, uint16_t opcode, uint8_t *data, size_t len);

int lora_lr_status_cmd(const struct device *dev, uint16_t opcode, uint32_t param,
		       uint8_t stats[2], uint32_t *irq_status);

int lora_lr_read_status(const struct device *dev, uint8_t stats[2], uint32_t *irq_status);

/* LR11xx data functions */
#ifdef CONFIG_LORA_LR11XX_NATIVE
int lora_lr_write_buffer(const struct device *dev, const uint8_t *data, size_t len);
int lora_lr_read_buffer(const struct device *dev, uint8_t offset, uint8_t *data, size_t len);
#endif

/* LR20xx data functions */
#ifdef CONFIG_LORA_LR20XX_NATIVE
int lora_lr_write_fifo(const struct device *dev, const uint8_t *data, size_t len);
int lora_lr_read_fifo(const struct device *dev, uint8_t *data, size_t len);
#endif

int lora_lr_set_irq_callback(const struct device *dev, void (*callback)(const struct device *dev));

void lora_lr_irq_enable(const struct device *dev);

int lora_lr_wakeup(const struct device *dev);

#endif /* ZEPHYR_DRIVERS_LORA_NATIVE_COMMON_LORA_LR_HAL_H_ */
