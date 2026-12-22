/*
 * Copyright (c) 2026 Amlogic, Inc. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SPI_SPI_AMLOGIC_SPICC_H_
#define ZEPHYR_DRIVERS_SPI_SPI_AMLOGIC_SPICC_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/util.h>

#include "spi_context.h"

typedef struct {
	uint32_t rxdata;    /* 0x00 */
	uint32_t txdata;    /* 0x04 */
	uint32_t conreg;    /* 0x08 */
	uint32_t intreg;    /* 0x0c */
	uint32_t dmareg;    /* 0x10 */
	uint32_t statreg;   /* 0x14 */
	uint32_t periodreg; /* 0x18 */
	uint32_t testreg;   /* 0x1c */
	uint32_t draddr;    /* 0x20 */
	uint32_t dwaddr;    /* 0x24 */
	uint32_t ld_cntl0;  /* 0x28 */
	uint32_t ld_cntl1;  /* 0x2c */
	uint32_t ld_raddr;  /* 0x30 */
	uint32_t ld_waddr;  /* 0x34 */
	uint32_t enh_ctl0;  /* 0x38 */
	uint32_t enh_ctl1;  /* 0x3c */
	uint32_t enh_ctl2;  /* 0x40 */
} spicc_regs_t;

/* CONREG fields */
#define SPICC_ENABLE             BIT(0)
#define SPICC_MODE_MASTER        BIT(1)
#define SPICC_XCH                BIT(2)
#define SPICC_SMC                BIT(3)
#define SPICC_POL                BIT(4)
#define SPICC_PHA                BIT(5)
#define SPICC_SSCTL              BIT(6)
#define SPICC_SSPOL              BIT(7)
#define SPICC_DRCTL_MASK         GENMASK(9, 8)
#define SPICC_DRCTL_IGNORE       0U
#define SPICC_DRCTL_FALLING      1U
#define SPICC_DRCTL_LOWLEVEL     2U
#define SPICC_CS_SHIFT           12
#define SPICC_CS_MASK            GENMASK(13, 12)
#define SPICC_DATARATE_MASK      GENMASK(18, 16)
#define SPICC_BIT_LENGTH_SHIFT   19
#define SPICC_BIT_LENGTH_MASK    GENMASK(24, 19)
#define SPICC_BURST_LENGTH_SHIFT 25
#define SPICC_BURST_LENGTH_MASK  GENMASK(31, 25)

#define SPICC_TX_FIFO_CAPACITY 15U

/* INTREG fields */
#define SPICC_INTREG_TE_EN BIT(0) /* TX FIFO empty */
#define SPICC_INTREG_TH_EN BIT(1) /* TX FIFO half full */
#define SPICC_INTREG_TF_EN BIT(2) /* TX FIFO full */
#define SPICC_INTREG_RR_EN BIT(3) /* RX FIFO ready */
#define SPICC_INTREG_RH_EN BIT(4) /* RX FIFO half full */
#define SPICC_INTREG_RF_EN BIT(5) /* RX FIFO full */
#define SPICC_INTREG_RO_EN BIT(6) /* RX FIFO overflow */
#define SPICC_INTREG_TC_EN BIT(7) /* Transfer complete */

/* DMAREG fields */
#define SPICC_DMA_ENABLE BIT(0)

/* When txfifo_count < threshold, request a read (dma->txfifo) burst. */
#define SPICC_TXFIFO_THRESHOLD_MASK GENMASK(5, 1)

/* When rxfifo_count > threshold, request a write (rxfifo->dma) burst. */
#define SPICC_RXFIFO_THRESHOLD_MASK GENMASK(10, 6)
#define SPICC_READ_BURST_MASK       GENMASK(14, 11)
#define SPICC_WRITE_BURST_MASK      GENMASK(18, 15)
#define SPICC_DMA_REQ_DEFAULT       8U
#define SPICC_DMA_URGENT            BIT(19)
#define SPICC_DMA_THREADID_MASK     GENMASK(25, 20)
#define SPICC_DMA_BURSTNUM_MASK     GENMASK(31, 26)

/* STATREG fields */
#define SPICC_STATREG_TE       BIT(0) /* TX FIFO empty */
#define SPICC_STATREG_TH       BIT(1) /* TX FIFO half full */
#define SPICC_STATREG_TF       BIT(2) /* TX FIFO full */
#define SPICC_STATREG_RR       BIT(3) /* RX FIFO ready */
#define SPICC_STATREG_RH       BIT(4) /* RX FIFO half full */
#define SPICC_STATREG_RF       BIT(5) /* RX FIFO full */
#define SPICC_STATREG_RO       BIT(6) /* RX FIFO overflow */
#define SPICC_STATREG_TC       BIT(7) /* Transfer complete */
#define SPICC_STATREG_RX_READY (SPICC_STATREG_RR | SPICC_STATREG_RF)

/* PERIODREG fields */
#define SPICC_PERIOD_MASK GENMASK(14, 0)

/* Only read TXCNT and RXCNT in TESTREG[9:0]. All other bits are for test only. */
#define SPICC_TEST_TXCNT_MASK GENMASK(4, 0)
#define SPICC_TEST_RXCNT_MASK GENMASK(9, 5)

/* LD_CNTL0 fields */
#define SPICC_LD_CNTL0_VSYNC_IRQ_SRC_SELECT       BIT(0)
#define SPICC_LD_CNTL0_DMA_EN_SET_BY_VSYNC        BIT(2)
#define SPICC_LD_CNTL0_XCH_EN_SET_BY_VSYNC        BIT(3)
#define SPICC_LD_CNTL0_DMA_READ_COUNTER_EN        BIT(4)
#define SPICC_LD_CNTL0_DMA_WRITE_COUNTER_EN       BIT(5)
#define SPICC_LD_CNTL0_DMA_RADDR_LOAD_BY_VSYNC    BIT(6)
#define SPICC_LD_CNTL0_DMA_WADDR_LOAD_BY_VSYNC    BIT(7)
#define SPICC_LD_CNTL0_DMA_ADDR_LOAD_FROM_LD_ADDR BIT(8)

/* LD_CNTL1 fields */
#define SPICC_LD_CNTL1_READ_COUNTER_MASK  GENMASK(15, 0)
#define SPICC_LD_CNTL1_WRITE_COUNTER_MASK GENMASK(31, 16)

/* ENH_CTL0 fields */
#define SPICC_ENH_CS_PRE_DELAY_MASK GENMASK(15, 0)
#define SPICC_ENH_DATARATE_MASK     GENMASK(23, 16)
#define SPICC_ENH_FIX_FACTOR_MULT   1U
#define SPICC_ENH_FIX_FACTOR_DIV    2U
#define SPICC_ENH_DATARATE_EN       BIT(24)
#define SPICC_ENH_MOSI_OEN          BIT(25)
#define SPICC_ENH_CLK_OEN           BIT(26)
#define SPICC_ENH_CS_OEN            BIT(27)
#define SPICC_ENH_CS_PRE_DELAY_EN   BIT(28)
#define SPICC_ENH_MAIN_CLK_AO       BIT(29)
#define SPICC_ENH_CLK_DIV_MAX       0xffU

/* ENH_CTL1 fields */
#define SPICC_ENH_MI_CAP_DELAY_EN   BIT(0)
#define SPICC_ENH_MI_CAP_DELAY_MASK GENMASK(9, 1)
#define SPICC_ENH_SI_CAP_DELAY_EN   BIT(14)
#define SPICC_ENH_DELAY_EN          BIT(15)
#define SPICC_ENH_SI_DELAY_EN       BIT(16)
#define SPICC_ENH_SI_DELAY_MASK     GENMASK(19, 17)
#define SPICC_ENH_MI_DELAY_EN       BIT(20)
#define SPICC_ENH_MI_DELAY_MASK     GENMASK(23, 21)
#define SPICC_ENH_MO_DELAY_EN       BIT(24)
#define SPICC_ENH_MO_DELAY_MASK     GENMASK(27, 25)
#define SPICC_ENH_MO_OEN_DELAY_EN   BIT(28)
#define SPICC_ENH_MO_OEN_DELAY_MASK GENMASK(31, 29)

/* ENH_CTL2 fields */
#define SPICC_ENH_TT_DELAY_MASK GENMASK(14, 0)
#define SPICC_ENH_TT_DELAY_EN   BIT(15)
#define SPICC_ENH_TI_DELAY_MASK GENMASK(30, 16)
#define SPICC_ENH_TI_DELAY_EN   BIT(31)

#define SPICC_RX_TIMEOUT_US 100U

/* SCLK = functional clock / (2 * (enh_div + 1)). */
#define SPICC_SCLK_FIXED_DIV 2U

struct spi_aml_spicc_config {
	volatile spicc_regs_t *regs;
	void (*irq_config_func)(const struct device *dev);
	const struct pinctrl_dev_config *pincfg;
	const struct device *clock_dev;
	clock_control_subsys_t bus_clock;
	clock_control_subsys_t kernel_clock;
	uint8_t native_cs_mask;
};

struct spi_aml_spicc_data {
	struct spi_context ctx;
	struct k_spinlock irq_lock;
	bool cs_active;
	const struct spi_config *caller;
	struct spi_config config;
};

#endif /* ZEPHYR_DRIVERS_SPI_SPI_AMLOGIC_SPICC_H_ */
