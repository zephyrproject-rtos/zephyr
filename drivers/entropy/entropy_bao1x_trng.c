/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_trng

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <bao1x_sce.h>

LOG_MODULE_REGISTER(entropy_bao1x_trng, CONFIG_ENTROPY_LOG_LEVEL);

/* Global registers of the engine */
#define SCE_BUSYSR   0x10
#define SCE_FIFOEN   0x30
#define SCE_FIFOCLR  0x34
#define SCE_FIFOCNT5 0x54

#define SCE_BUSYSR_TRNG   BIT(0)
/* The segment RNGB of the RAM of the engine is behind FIFO 5 */
#define SCE_FIFO_RNGB     5U
#define SCE_FIFOCLR_FIFO  0xff00U
#define SCE_FIFOCNT_COUNT GENMASK(15, 4)

/* Registers of the generator */
#define TRNG_CRSRC    0x00
#define TRNG_CRANA    0x04
#define TRNG_POSTPROC 0x08
#define TRNG_OPT      0x0c
#define TRNG_AR       0x14
#define TRNG_FR       0x18
#define TRNG_CHAIN0   0x40
#define TRNG_CHAIN1   0x44

#define TRNG_CRSRC_RNGLF_EN  BIT(0)
#define TRNG_CRSRC_RNGHF_EN  BIT(1)
#define TRNG_CRSRC_RNGLF_SEL GENMASK(4, 2)
#define TRNG_CRSRC_RNGHF_CFG GENMASK(11, 5)
#define TRNG_CRSRC_CHAINCUT  BIT(12)

#define TRNG_CRANA_ANAVLD GENMASK(7, 0)
#define TRNG_CRANA_ANAEN  GENMASK(15, 8)

#define TRNG_POSTPROC_GEN_EN        BIT(0)
#define TRNG_POSTPROC_OPT           GENMASK(5, 4)
#define TRNG_POSTPROC_OPT_AUTO_AES  2U
#define TRNG_POSTPROC_HLTHTEST_LEN  GENMASK(11, 6)
#define TRNG_POSTPROC_GEN_INTVAL    GENMASK(13, 12)
#define TRNG_POSTPROC_RESEED_INTVAL GENMASK(15, 14)

#define TRNG_OPT_RNGCNT GENMASK(15, 0)
#define TRNG_OPT_SEGSEL BIT(16)

#define TRNG_AR_START 0x5aU
#define TRNG_AR_STOP  0xa5U

#define TRNG_FR_DONE BIT(0)

/* The generator writes blocks of four words, and the segment holds 64 of them */
#define TRNG_BLOCK_WORDS 4U
#define TRNG_MAX_BLOCKS  64U

struct entropy_bao1x_config {
	DEVICE_MMIO_NAMED_ROM(trng);
	DEVICE_MMIO_NAMED_ROM(ctrl);
	DEVICE_MMIO_NAMED_ROM(buf);
	void (*irq_config)(void);
};

struct entropy_bao1x_data {
	DEVICE_MMIO_NAMED_RAM(trng);
	DEVICE_MMIO_NAMED_RAM(ctrl);
	DEVICE_MMIO_NAMED_RAM(buf);
	struct k_sem lock;
	struct k_sem done;
};

#define DEV_CFG(dev)  ((const struct entropy_bao1x_config *)(dev)->config)
#define DEV_DATA(dev) ((struct entropy_bao1x_data *)(dev)->data)

static uint32_t entropy_bao1x_available(const struct device *dev)
{
	return FIELD_GET(SCE_FIFOCNT_COUNT,
			 sys_read32(DEVICE_MMIO_NAMED_GET(dev, ctrl) + SCE_FIFOCNT5));
}

static bool entropy_bao1x_running(const struct device *dev)
{
	return (sys_read32(DEVICE_MMIO_NAMED_GET(dev, ctrl) + SCE_BUSYSR) & SCE_BUSYSR_TRNG) != 0U;
}

/*
 * Moves the words that wait in the FIFO to the buffer. A read of the segment takes the
 * oldest word of the FIFO, whichever of its addresses is read, and stalls the bus while
 * the FIFO is empty.
 */
static void entropy_bao1x_drain(const struct device *dev, uint8_t **buffer, uint16_t *length)
{
	uint32_t words = entropy_bao1x_available(dev);

	while (*length > 0U && words > 0U) {
		const uint32_t word = sys_read32(DEVICE_MMIO_NAMED_GET(dev, buf));
		const size_t count = MIN(*length, sizeof(word));

		memcpy(*buffer, &word, count);
		*buffer += count;
		*length -= count;
		words--;
	}
}

/* Starts a run for the given number of bytes, with the FIFO empty */
static void entropy_bao1x_start(const struct device *dev, uint16_t length)
{
	const mm_reg_t trng = DEVICE_MMIO_NAMED_GET(dev, trng);
	const uint32_t blocks =
		MIN(DIV_ROUND_UP(length, TRNG_BLOCK_WORDS * sizeof(uint32_t)), TRNG_MAX_BLOCKS);

	sys_write32(SCE_FIFOCLR_FIFO | SCE_FIFO_RNGB,
		    DEVICE_MMIO_NAMED_GET(dev, ctrl) + SCE_FIFOCLR);
	sys_write32(TRNG_FR_DONE, trng + TRNG_FR);

	/*
	 * The settings of the vendor SDK: both oscillators at their highest settings, all
	 * eight noise sources, and its choice of taps of the delay chain.
	 */
	sys_write32(TRNG_CRSRC_RNGLF_EN | TRNG_CRSRC_RNGHF_EN | TRNG_CRSRC_RNGLF_SEL |
			    TRNG_CRSRC_RNGHF_CFG | TRNG_CRSRC_CHAINCUT,
		    trng + TRNG_CRSRC);
	sys_write32(TRNG_CRANA_ANAEN | TRNG_CRANA_ANAVLD, trng + TRNG_CRANA);
	sys_write32(0xfffffffeU, trng + TRNG_CHAIN0);
	sys_write32(0xfffffffcU, trng + TRNG_CHAIN1);
	/* The engine conditions the raw bits with AES-128 by itself */
	sys_write32(TRNG_POSTPROC_GEN_EN |
			    FIELD_PREP(TRNG_POSTPROC_OPT, TRNG_POSTPROC_OPT_AUTO_AES) |
			    FIELD_PREP(TRNG_POSTPROC_HLTHTEST_LEN, 32U) | TRNG_POSTPROC_GEN_INTVAL |
			    TRNG_POSTPROC_RESEED_INTVAL,
		    trng + TRNG_POSTPROC);
	sys_write32(TRNG_OPT_SEGSEL | FIELD_PREP(TRNG_OPT_RNGCNT, blocks), trng + TRNG_OPT);

	sys_write32(TRNG_AR_START, trng + TRNG_AR);
}

static int entropy_bao1x_get_entropy(const struct device *dev, uint8_t *buffer, uint16_t length)
{
	struct entropy_bao1x_data *data = dev->data;
	int ret = 0;

	(void)k_sem_take(&data->lock, K_FOREVER);
	/* The public key engine resets the control state of the SCE, and a run with it */
	bao1x_sce_lock();

	while (length > 0U) {
		/*
		 * A caller of entropy_get_entropy_isr() can take words of this run and start
		 * and stop runs of its own, so every pass takes what is there and starts a
		 * run only if none is in progress.
		 */
		unsigned int key = irq_lock();

		entropy_bao1x_drain(dev, &buffer, &length);
		if (length > 0U && !entropy_bao1x_running(dev)) {
			k_sem_reset(&data->done);
			entropy_bao1x_start(dev, length);
		}
		irq_unlock(key);

		if (length == 0U) {
			break;
		}

		if (k_sem_take(&data->done, K_MSEC(CONFIG_ENTROPY_BAO1X_TRNG_TIMEOUT_MS)) != 0 &&
		    entropy_bao1x_available(dev) == 0U) {
			LOG_ERR("no random words");
			sys_write32(TRNG_AR_STOP, DEVICE_MMIO_NAMED_GET(dev, trng) + TRNG_AR);
			ret = -EIO;
			break;
		}
	}

	bao1x_sce_unlock();
	k_sem_give(&data->lock);

	return ret;
}

static int entropy_bao1x_get_entropy_isr(const struct device *dev, uint8_t *buffer, uint16_t length,
					 uint32_t flags)
{
	const uint16_t wanted = length;
	unsigned int key = irq_lock();
	bool started = false;

	entropy_bao1x_drain(dev, &buffer, &length);

	while ((flags & ENTROPY_BUSYWAIT) != 0U && length > 0U) {
		if (!entropy_bao1x_running(dev)) {
			entropy_bao1x_start(dev, length);
			started = true;
		}

		if (!WAIT_FOR(entropy_bao1x_available(dev) > 0U,
			      CONFIG_ENTROPY_BAO1X_TRNG_TIMEOUT_MS * USEC_PER_MSEC,
			      k_busy_wait(10))) {
			break;
		}

		entropy_bao1x_drain(dev, &buffer, &length);
	}

	/* Do not leave a run behind that nobody waits for */
	if (started) {
		sys_write32(TRNG_AR_STOP, DEVICE_MMIO_NAMED_GET(dev, trng) + TRNG_AR);
	}

	irq_unlock(key);

	if ((flags & ENTROPY_BUSYWAIT) != 0U && length > 0U) {
		return -EIO;
	}

	return wanted - length;
}

static void entropy_bao1x_isr(const struct device *dev)
{
	struct entropy_bao1x_data *data = dev->data;

	sys_write32(TRNG_FR_DONE, DEVICE_MMIO_NAMED_GET(dev, trng) + TRNG_FR);
	k_sem_give(&data->done);
}

static int entropy_bao1x_init(const struct device *dev)
{
	const struct entropy_bao1x_config *cfg = dev->config;
	struct entropy_bao1x_data *data = dev->data;
	mm_reg_t ctrl;

	DEVICE_MMIO_NAMED_MAP(dev, trng, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, ctrl, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, buf, K_MEM_CACHE_NONE);
	ctrl = DEVICE_MMIO_NAMED_GET(dev, ctrl);

	k_sem_init(&data->lock, 1, 1);
	k_sem_init(&data->done, 0, 1);

	sys_write32(TRNG_AR_STOP, DEVICE_MMIO_NAMED_GET(dev, trng) + TRNG_AR);
	sys_write32(sys_read32(ctrl + SCE_FIFOEN) | BIT(SCE_FIFO_RNGB), ctrl + SCE_FIFOEN);
	sys_write32(SCE_FIFOCLR_FIFO | SCE_FIFO_RNGB, ctrl + SCE_FIFOCLR);

	cfg->irq_config();

	return 0;
}

static DEVICE_API(entropy, entropy_bao1x_api) = {
	.get_entropy = entropy_bao1x_get_entropy,
	.get_entropy_isr = entropy_bao1x_get_entropy_isr,
};

/*
 * The registers are memory mapped and the interrupt goes through a bank of the SoC, so
 * the device can only be set up once the MMU and the bank are, in PRE_KERNEL_2.
 */
#define ENTROPY_BAO1X_INIT(n)                                                                      \
	static void entropy_bao1x_irq_config_##n(void)                                             \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, entropy_bao1x_isr, DEVICE_DT_INST_GET(n), 0);      \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static struct entropy_bao1x_data entropy_bao1x_data_##n;                                   \
                                                                                                   \
	static const struct entropy_bao1x_config entropy_bao1x_cfg_##n = {                         \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(trng, DT_DRV_INST(n)),                          \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(ctrl, DT_DRV_INST(n)),                          \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(buf, DT_DRV_INST(n)),                           \
		.irq_config = entropy_bao1x_irq_config_##n,                                        \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, entropy_bao1x_init, NULL, &entropy_bao1x_data_##n,                \
			      &entropy_bao1x_cfg_##n, PRE_KERNEL_2, CONFIG_ENTROPY_INIT_PRIORITY,  \
			      &entropy_bao1x_api);

DT_INST_FOREACH_STATUS_OKAY(ENTROPY_BAO1X_INIT)
