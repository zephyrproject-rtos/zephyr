/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT litex_liteeth_ptp_clock

#include <zephyr/device.h>
#include <zephyr/drivers/misc/litex/litex_csr.h>
#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* Rate offset: signed 64-bit scaled parts per million, in two CSR words */
#define ADJUST_RATE_WORDS 2

/* Time: nanoseconds in bits 31-0 and seconds in bits 79-32, in three CSR words */
#define TIME_WORDS 3

struct ptp_clock_litex_config {
	mem_addr_t adjust_rate_addr;
	mem_addr_t time_latch_addr;
	mem_addr_t time_addr;
	mem_addr_t set_time_addr;
	mem_addr_t set_addr;
	mem_addr_t adjust_addr;
};

struct ptp_clock_litex_data {
	struct k_spinlock lock;
};

static int ptp_clock_litex_set(const struct device *dev, struct net_ptp_time *tm)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_litex_config *config = dev->config;
	struct ptp_clock_litex_data *data = dev->data;
	uint32_t time_reg[TIME_WORDS];
	k_spinlock_key_t key;

	if (tm->nanosecond >= NSEC_PER_SEC) {
		return -EINVAL;
	}

	time_reg[0] = tm->nanosecond;
	time_reg[1] = (uint32_t)tm->second;
	time_reg[2] = (uint32_t)(tm->second >> 32) & 0xffff;

	key = k_spin_lock(&data->lock);
	litex_write32_array(config->set_time_addr, time_reg, TIME_WORDS);
	sys_write32(1, config->set_addr);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int ptp_clock_litex_get(const struct device *dev, struct net_ptp_time *tm)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_litex_config *config = dev->config;
	struct ptp_clock_litex_data *data = dev->data;
	uint32_t time_reg[TIME_WORDS];
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);
	sys_write32(1, config->time_latch_addr);
	litex_read32_array(config->time_addr, time_reg, TIME_WORDS);
	k_spin_unlock(&data->lock, key);

	tm->nanosecond = time_reg[0];
	tm->second = ((uint64_t)(time_reg[2] & 0xffff) << 32) | time_reg[1];

	return 0;
}

static int ptp_clock_litex_adjust(const struct device *dev, int increment)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_litex_config *config = dev->config;

	/* The clock steps by less than a second at a time */
	if ((increment <= -(int)NSEC_PER_SEC) || (increment >= (int)NSEC_PER_SEC)) {
		return -EINVAL;
	}

	/* The step is applied by the write, along with the tick of that cycle */
	sys_write32((uint32_t)increment, config->adjust_addr);

	return 0;
}

static void ptp_clock_litex_write_rate(const struct device *dev, int64_t scaled_ppm)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct ptp_clock_litex_config *config = dev->config;
	struct ptp_clock_litex_data *data = dev->data;
	uint32_t rate[ADJUST_RATE_WORDS];
	k_spinlock_key_t key;

	rate[0] = (uint32_t)scaled_ppm;
	rate[1] = (uint32_t)((uint64_t)scaled_ppm >> 32);

	/* The words are taken by the clock all at once, with the last one written */
	key = k_spin_lock(&data->lock);
	litex_write32_array(config->adjust_rate_addr, rate, ADJUST_RATE_WORDS);
	k_spin_unlock(&data->lock, key);
}

static int ptp_clock_litex_adjust_rate(const struct device *dev, int64_t scaled_ppm)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const int64_t limit = 1000000 * PTP_CLOCK_SCALED_PPM_ONE;

	/* The clock computes its tick from the offset, which it takes within +-100 % */
	if ((scaled_ppm < -limit) || (scaled_ppm > limit)) {
		return -ERANGE;
	}

	ptp_clock_litex_write_rate(dev, scaled_ppm);

	return 0;
}

static int ptp_clock_litex_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	/* A rate offset may be left from before a reboot */
	ptp_clock_litex_write_rate(dev, 0);

	return 0;
}

static DEVICE_API(ptp_clock, ptp_clock_litex_api) = {
	.set = ptp_clock_litex_set,
	.get = ptp_clock_litex_get,
	.adjust = ptp_clock_litex_adjust,
	.adjust_rate = ptp_clock_litex_adjust_rate,
};

#define PTP_CLOCK_LITEX_INIT(n)                                                                    \
	BUILD_ASSERT(DT_INST_REG_SIZE_BY_NAME(n, adjust_rate) == ADJUST_RATE_WORDS * 4,            \
		     "adjust_rate is expected in two 32-bit CSR words");                           \
	BUILD_ASSERT(DT_INST_REG_SIZE_BY_NAME(n, time) == TIME_WORDS * 4,                          \
		     "time is expected in three 32-bit CSR words");                                \
                                                                                                   \
	static struct ptp_clock_litex_data ptp_clock_litex_data_##n;                               \
                                                                                                   \
	static const struct ptp_clock_litex_config ptp_clock_litex_config_##n = {                  \
		.adjust_rate_addr = DT_INST_REG_ADDR_BY_NAME(n, adjust_rate),                      \
		.time_latch_addr = DT_INST_REG_ADDR_BY_NAME(n, time_latch),                        \
		.time_addr = DT_INST_REG_ADDR_BY_NAME(n, time),                                    \
		.set_time_addr = DT_INST_REG_ADDR_BY_NAME(n, set_time),                            \
		.set_addr = DT_INST_REG_ADDR_BY_NAME(n, set),                                      \
		.adjust_addr = DT_INST_REG_ADDR_BY_NAME(n, adjust),                                \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, ptp_clock_litex_init, NULL, &ptp_clock_litex_data_##n,            \
			      &ptp_clock_litex_config_##n, POST_KERNEL,                            \
			      CONFIG_PTP_CLOCK_INIT_PRIORITY, &ptp_clock_litex_api);

DT_INST_FOREACH_STATUS_OKAY(PTP_CLOCK_LITEX_INIT)
