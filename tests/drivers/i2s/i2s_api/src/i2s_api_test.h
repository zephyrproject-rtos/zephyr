/*
 * Copyright (c) 2017 comsuisse AG
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef I2S_API_TEST_H
#define I2S_API_TEST_H

#include <zephyr/kernel.h>
#include <zephyr/drivers/i2s.h>

extern struct k_mem_slab rx_mem_slab;
extern struct k_mem_slab tx_mem_slab;

#define SAMPLE_NO	32
#define TIMEOUT		2000
#define FRAME_CLK_FREQ	8000

#if defined(CONFIG_I2S_TEST_FORMAT_PCM_SHORT)
#define FORMAT   I2S_FMT_DATA_FORMAT_PCM_SHORT
#define CHANNELS CONFIG_I2S_TEST_CHANNELS
#elif defined(CONFIG_I2S_TEST_FORMAT_PCM_LONG)
#define FORMAT   I2S_FMT_DATA_FORMAT_PCM_LONG
#define CHANNELS CONFIG_I2S_TEST_CHANNELS
#else
#define FORMAT   I2S_FMT_DATA_FORMAT_I2S
#define CHANNELS 2
#endif

extern int16_t data_l[SAMPLE_NO];
extern int16_t data_r[SAMPLE_NO];

extern const struct device *dev_i2s_rx;
extern const struct device *dev_i2s_tx;
extern const struct device *dev_i2s;
extern bool dir_both_supported;

#ifdef CONFIG_I2S_TEST_SEPARATE_DEVICES
#define I2S_DEV_NODE_RX DT_ALIAS(i2s_rx0)
#define I2S_DEV_NODE_TX DT_ALIAS(i2s_tx0)
#else
/* Half-duplex devices and overlays shared with separate-device scenarios have no i2s-rxtx0 */
#define I2S_DEV_NODE_RX                                                                            \
	COND_CODE_1(DT_HAS_ALIAS(i2s_rxtx0), (DT_ALIAS(i2s_rxtx0)), (DT_ALIAS(i2s_rx0)))
#define I2S_DEV_NODE_TX I2S_DEV_NODE_RX
#endif

/* A block holds data_l and data_r interleaved. In a one-channel format they are
 * consecutive frames, so a block stays larger than a typical hardware FIFO and
 * the test timing does not depend on the number of channels.
 */
#define BLOCK_SIZE (2 * sizeof(data_l))

#define I2S_TEST_CLK_OPTS_EXTRA \
	(IS_ENABLED(CONFIG_TEST_I2S_BIT_CLK_GATED) ? I2S_OPT_BIT_CLK_GATED : 0)
#define I2S_API_TEST_OPTS (I2S_OPT_FRAME_CLK_CONTROLLER | I2S_OPT_BIT_CLK_CONTROLLER | \
			   I2S_TEST_CLK_OPTS_EXTRA)

#define NUM_RX_BLOCKS	4
#define NUM_TX_BLOCKS	4

#define I2S_STATE_TIMEOUT K_MSEC(50)

/* Drivers known to implement i2s_get_state(). For these, I2S_STATE_UNKNOWN is
 * a test failure instead of a skipped check.
 */
#define I2S_TEST_STATE_REQUIRED DT_HAS_COMPAT_STATUS_OKAY(zephyr_native_sim_i2s)

int tx_block_write(const struct device *dev_i2s, int att, int err);
int rx_block_read(const struct device *dev_i2s, int att);

void fill_buf_const(int16_t *tx_block, int16_t val_l, int16_t val_r);
int verify_buf_const(int16_t *rx_block, int16_t val_l, int16_t val_r);

int configure_stream(const struct device *dev_i2s, enum i2s_dir dir);

int i2s_check_state(const struct device *dev_i2s, enum i2s_dir dir, enum i2s_state expected_state,
		    k_timeout_t timeout);

#endif
