/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SDHC_SDHC_DWCMSHC_H_
#define ZEPHYR_DRIVERS_SDHC_SDHC_DWCMSHC_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/util.h>

#define SDHCI_DMA_ADDRESS     0x00U
#define SDHCI_BLOCK_SIZE      0x04U
#define SDHCI_BLOCK_COUNT     0x06U
#define SDHCI_ARGUMENT        0x08U
#define SDHCI_TRANSFER_MODE   0x0cU
#define SDHCI_COMMAND         0x0eU
#define SDHCI_RESPONSE        0x10U
#define SDHCI_BUFFER          0x20U
#define SDHCI_PRESENT_STATE   0x24U
#define SDHCI_HOST_CONTROL    0x28U
#define SDHCI_POWER_CONTROL   0x29U
#define SDHCI_CLOCK_CONTROL   0x2cU
#define SDHCI_TIMEOUT_CONTROL 0x2eU
#define SDHCI_SOFTWARE_RESET  0x2fU
#define SDHCI_INT_STATUS      0x30U
#define SDHCI_INT_ENABLE      0x34U
#define SDHCI_SIGNAL_ENABLE   0x38U
#define SDHCI_HOST_CONTROL2   0x3eU
#define SDHCI_CAPABILITIES    0x40U
#define SDHCI_CAPABILITIES_1  0x44U
#define SDHCI_ADMA_ERR_STAT   0x54U
#define SDHCI_ADMA_ADDRESS    0x58U
#define SDHCI_HOST_VERSION    0xfeU

#define SDHCI_CMD_INHIBIT     BIT(0)
#define SDHCI_DATA_INHIBIT    BIT(1)
#define SDHCI_SPACE_AVAILABLE BIT(10)
#define SDHCI_DATA_AVAILABLE  BIT(11)
#define SDHCI_CARD_INSERTED   BIT(16)
#define SDHCI_DATA_0_LVL      BIT(20)

#define SDHCI_CTRL_4BITBUS  BIT(1)
#define SDHCI_CTRL_HISPD    BIT(2)
#define SDHCI_CTRL_DMA_MASK (BIT(3) | BIT(4))
#define SDHCI_CTRL_ADMA32   BIT(4)
#define SDHCI_CTRL_8BITBUS  BIT(5)

#define SDHCI_POWER_ON  BIT(0)
#define SDHCI_POWER_180 0x0aU
#define SDHCI_POWER_300 0x0cU
#define SDHCI_POWER_330 0x0eU

#define SDHCI_CLOCK_INT_EN     BIT(0)
#define SDHCI_CLOCK_INT_STABLE BIT(1)
#define SDHCI_CLOCK_CARD_EN    BIT(2)
#define SDHCI_PROG_CLOCK_MODE  BIT(5)

#define SDHCI_DIVIDER_SHIFT    8U
#define SDHCI_DIVIDER_HI_SHIFT 6U
#define SDHCI_DIV_MASK         0xffU
#define SDHCI_DIV_HI_MASK      0x300U
#define SDHCI_DIV_MASK_LEN     8U
#define SDHCI_MAX_DIV_SPEC_200 256U
#define SDHCI_MAX_DIV_SPEC_300 2046U
#define SDHCI_MAX_DIV_PROG_CLK 1024U

#define SDHCI_RESET_ALL  BIT(0)
#define SDHCI_RESET_CMD  BIT(1)
#define SDHCI_RESET_DATA BIT(2)

#define SDHCI_INT_RESPONSE    BIT(0)
#define SDHCI_INT_DATA_END    BIT(1)
#define SDHCI_INT_DMA_END     BIT(3)
#define SDHCI_INT_SPACE_AVAIL BIT(4)
#define SDHCI_INT_DATA_AVAIL  BIT(5)
#define SDHCI_INT_ERROR       BIT(15)
#define SDHCI_INT_CMD_TIMEOUT BIT(16)
#define SDHCI_INT_TIMEOUT     (BIT(16) | BIT(20))
#define SDHCI_INT_ALL_MASK    0xffffffffU
#define SDHCI_INT_CMD_MASK    (SDHCI_INT_RESPONSE | GENMASK(19, 16))
#define SDHCI_INT_DATA_MASK                                                                        \
	(SDHCI_INT_DATA_END | SDHCI_INT_DMA_END | SDHCI_INT_SPACE_AVAIL | SDHCI_INT_DATA_AVAIL |   \
	 GENMASK(28, 20))

#define SDHCI_CMD_RESP_NONE       0x00U
#define SDHCI_CMD_RESP_LONG       0x01U
#define SDHCI_CMD_RESP_SHORT      0x02U
#define SDHCI_CMD_RESP_SHORT_BUSY 0x03U
#define SDHCI_CMD_CRC             BIT(3)
#define SDHCI_CMD_INDEX           BIT(4)
#define SDHCI_CMD_DATA            BIT(5)
#define SDHCI_MAKE_CMD(c, f)      ((uint16_t)((((c) & 0x3fU) << 8U) | ((f) & 0xffU)))

#define SDHCI_TRNS_DMA                   BIT(0)
#define SDHCI_TRNS_BLK_CNT_EN            BIT(1)
#define SDHCI_TRNS_AUTO_CMD12            BIT(2)
#define SDHCI_TRNS_READ                  BIT(4)
#define SDHCI_TRNS_MULTI                 BIT(5)
#define SDHCI_MAKE_BLKSZ(boundary, size)                                                           \
	((uint16_t)((((boundary) & 0x7U) << 12U) | ((size) & 0xfffU)))
#define SDHCI_DEFAULT_BOUNDARY_ARG 7U
#define SDHCI_MAX_BLOCK_SIZE       2048U

#define SDHCI_CTRL_UHS_MASK    0x0007U
#define SDHCI_CTRL_UHS_SDR12   0x0000U
#define SDHCI_CTRL_UHS_SDR25   0x0001U
#define SDHCI_CTRL_UHS_SDR50   0x0002U
#define SDHCI_CTRL_UHS_SDR104  0x0003U
#define SDHCI_CTRL_UHS_DDR50   0x0004U
#define SDHCI_CTRL_UHS_HS400   0x0007U
#define SDHCI_CTRL_VDD_180     BIT(3)
#define SDHCI_CTRL_EXEC_TUNING BIT(6)
#define SDHCI_CTRL_TUNED_CLK   BIT(7)

#define SDHCI_SPEC_200       1U
#define SDHCI_SPEC_300       2U
#define SDHCI_GET_VERSION(v) ((v) & 0xffU)

#define SDHCI_CAP_8BIT               BIT(18)
#define SDHCI_CAP_ADMA2              BIT(19)
#define SDHCI_CAP_HISPD              BIT(21)
#define SDHCI_CAP_SDMA               BIT(22)
#define SDHCI_CAP_330                BIT(24)
#define SDHCI_CAP_300                BIT(25)
#define SDHCI_CAP_180                BIT(26)
#define SDHCI_CAP_CLOCK_BASE_MASK    GENMASK(13, 8)
#define SDHCI_CAP_CLOCK_V3_BASE_MASK GENMASK(15, 8)
#define SDHCI_CAP_CLOCK_BASE_SHIFT   8U
#define SDHCI_CAP1_SDR50             BIT(0)
#define SDHCI_CAP1_SDR104            BIT(1)
#define SDHCI_CAP1_DDR50             BIT(2)
#define SDHCI_CLOCK_MUL_MASK         GENMASK(23, 16)
#define SDHCI_CLOCK_MUL_SHIFT        16U

#define SDHCI_ADMA2_ALIGN      4U
#define SDHCI_ADMA2_MAX_LEN    65536U
#define SDHCI_ADMA2_NUM_DESC   128U
#define SDHCI_DWCMSHC_BOUNDARY (128U * 1024U * 1024U)

#if defined(CONFIG_DCACHE_LINE_SIZE) && (CONFIG_DCACHE_LINE_SIZE > 4)
#define SDHCI_ADMA2_DESC_ALIGN CONFIG_DCACHE_LINE_SIZE
#else
#define SDHCI_ADMA2_DESC_ALIGN SDHCI_ADMA2_ALIGN
#endif

struct sdhc_dwcmshc_adma2_desc {
	uint16_t cmd;
	uint16_t len;
	uint32_t addr;
} __packed __aligned(4);

#define SDHCI_ADMA2_VALID BIT(0)
#define SDHCI_ADMA2_END   BIT(1)
#define SDHCI_ADMA2_INT   BIT(2)
#define SDHCI_ADMA2_TRAN  BIT(5)

/* Host-level transfer engines selected after capability and policy checks. */
#define SDHCI_HOST_USE_ADMA2 BIT(0)

/* Platform deviations from the standard SDHCI capabilities. */
#define SDHCI_QUIRK_BROKEN_ADMA2 BIT(0)

struct sdhc_dwcmshc_ops {
	int (*init)(const struct device *dev);
	/* Perform platform reset sequencing and the requested SDHCI software reset. */
	int (*reset)(const struct device *dev, uint8_t mask);
	/*
	 * Perform the complete platform-specific clock transition. When this callback
	 * is present, the common layer does not program the SDHCI clock divider or
	 * enable the internal and card clocks.
	 */
	int (*set_clock)(const struct device *dev, uint32_t clock);
	void (*set_ios_post)(const struct device *dev, struct sdhc_io *ios);
	/* Optional platform-specific register dump used after request failures. */
	void (*dump_regs)(const struct device *dev, const char *reason);
	/* Optional platform-specific card detect callback. When present,
	 * SDHCI_CARD_INSERTED is ignored and this callback is used instead
	 */
	int (*card_detect)(const struct device *dev);
};

struct sdhc_dwcmshc_host_config {
	DEVICE_MMIO_ROM;
	uint32_t max_bus_freq;
	uint32_t min_bus_freq;
	uint32_t power_delay_ms;
	uint32_t bus_width;
	bool non_removable;
	bool mmc_hs200_1_8v;
	bool mmc_hs400_1_8v;
	bool mmc_hs400_enhanced_strobe;
	const struct sdhc_dwcmshc_ops *ops;
	const void *platform_config;
	/* Connect and enable the controller interrupt, which runs sdhc_dwcmshc_isr(). */
	void (*irq_config_func)(const struct device *dev);
};

struct sdhc_dwcmshc_host {
	DEVICE_MMIO_RAM;
	struct sdhc_io ios;
	uint32_t clock;
	uint32_t max_clk;
	uint32_t caps;
	uint32_t caps1;
	uint32_t flags;
	uint32_t quirks;
	uint16_t version;
	uint8_t clk_mul;
	void *platform_data;
	/* Interrupt status bits the ISR acknowledged since the request started. */
	struct k_event irq_event;
	/* Serializes requests, bus changes, resets and tuning, which share irq_event. */
	struct k_mutex lock;
	/* Keep descriptor table on whole cache lines so flushes do not share lines with state. */
	struct sdhc_dwcmshc_adma2_desc adma_desc[SDHCI_ADMA2_NUM_DESC]
		__aligned(SDHCI_ADMA2_DESC_ALIGN);
};

/* Zephyr device data and configuration point directly to these common host structures. */
static inline struct sdhc_dwcmshc_host *sdhc_dwcmshc_get_host(const struct device *dev)
{
	return (struct sdhc_dwcmshc_host *)dev->data;
}

static inline const struct sdhc_dwcmshc_host_config *
sdhc_dwcmshc_get_config(const struct device *dev)
{
	return (const struct sdhc_dwcmshc_host_config *)dev->config;
}

/* Internal helpers shared by the common and platform-specific layers. */
uint16_t sdhc_dwcmshc_calc_clk(const struct sdhc_dwcmshc_host *host, uint32_t input_clk,
			       uint32_t clock, uint32_t *divider);
int sdhc_dwcmshc_enable_clk(mm_reg_t base, uint16_t clk);
int sdhc_dwcmshc_sw_reset(const struct device *dev, uint8_t mask);
int sdhc_dwcmshc_wait_inhibit_clear(mm_reg_t base, uint32_t mask, k_timeout_t timeout);

static inline uint8_t sdhc_dwcmshc_read8(mm_reg_t base, uint32_t reg)
{
	return sys_read8((mem_addr_t)base + reg);
}

static inline uint16_t sdhc_dwcmshc_read16(mm_reg_t base, uint32_t reg)
{
	return sys_read16((mem_addr_t)base + reg);
}

static inline uint32_t sdhc_dwcmshc_read32(mm_reg_t base, uint32_t reg)
{
	return sys_read32((mem_addr_t)base + reg);
}

static inline void sdhc_dwcmshc_write8(mm_reg_t base, uint8_t val, uint32_t reg)
{
	sys_write8(val, (mem_addr_t)base + reg);
}

static inline void sdhc_dwcmshc_write16(mm_reg_t base, uint16_t val, uint32_t reg)
{
	sys_write16(val, (mem_addr_t)base + reg);
}

static inline void sdhc_dwcmshc_write32(mm_reg_t base, uint32_t val, uint32_t reg)
{
	sys_write32(val, (mem_addr_t)base + reg);
}

int sdhc_dwcmshc_init(const struct device *dev);
void sdhc_dwcmshc_isr(const struct device *dev);
int sdhc_dwcmshc_reset(const struct device *dev);
int sdhc_dwcmshc_request(const struct device *dev, struct sdhc_command *cmd,
			 struct sdhc_data *data);
int sdhc_dwcmshc_set_io(const struct device *dev, struct sdhc_io *ios);
int sdhc_dwcmshc_get_card_present(const struct device *dev);
int sdhc_dwcmshc_execute_tuning(const struct device *dev);
int sdhc_dwcmshc_card_busy(const struct device *dev);
int sdhc_dwcmshc_get_host_props(const struct device *dev, struct sdhc_host_props *props);

#endif /* ZEPHYR_DRIVERS_SDHC_SDHC_DWCMSHC_H_ */
