/*
 * Copyright (c) 2024 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcm_i2c

#include <string.h>

#include <soc.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/i2c/i2c.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(i2c_npcm, CONFIG_I2C_LOG_LEVEL);

/*
 * I2C device registers
 */
struct i2c_reg {
	/* [0x00] I2C Serial Data */
	volatile uint8_t SMBnSDA;
	volatile uint8_t RESERVE0[1];
	/* [0x02] I2C Status */
	volatile uint8_t SMBnST;
	volatile uint8_t RESERVE1[1];
	/* [0x04] I2C Control Status */
	volatile uint8_t SMBnCST;
	volatile uint8_t RESERVE2[1];
	/* [0x06] I2C Control 1 */
	volatile uint8_t SMBnCTL1;
	volatile uint8_t RESERVE3[1];
	/* [0x08] I2C Own Address 1 */
	volatile uint8_t SMBnADDR1;
	/* [0x09] Timeout Status */
	volatile uint8_t TIMEOUT_ST;
	/* [0x0A] I2C Control 2 */
	volatile uint8_t SMBnCTL2;
	/* [0x0B] Timeout Enable */
	volatile uint8_t TIMEOUT_EN;
	/* [0x0C] I2C Own Address 2 */
	volatile uint8_t SMBnADDR2;
	volatile uint8_t RESERVE4[1];
	/* [0x0E] I2C Control 3 */
	volatile uint8_t SMBnCTL3;
	/* [0x0F] DMA Control */
	volatile uint8_t DMA_CTRL;
	/* [0x10] I2C Own Address 3 */
	volatile uint8_t SMBnADDR3;
	/* [0x11] I2C Own Address 7 */
	volatile uint8_t SMBnADDR7;
	/* [0x12] I2C Own Address 4 */
	volatile uint8_t SMBnADDR4;
	/* [0x13] I2C Own Address 8 */
	volatile uint8_t SMBnADDR8;
	/* [0x14] I2C Own Address 5 */
	volatile uint8_t SMBnADDR5;
	/* [0x15] I2C Own Address 9 */
	volatile uint8_t SMBnADDR9;
	/* [0x16] I2C Own Address 6 */
	volatile uint8_t SMBnADDR6;
	/* [0x17] I2C Own Address 10 */
	volatile uint8_t SMBnADDR10;
	/* [0x18] I2C Control Status 2 */
	volatile uint8_t SMBnCST2;
	/* [0x19] I2C Control Status 3 */
	volatile uint8_t SMBnCST3;
	/* [0x1A] I2C Control 4 */
	volatile uint8_t SMBnCTL4;
	/* [0x1B] I2C Control 5 */
	volatile uint8_t SMBnCTL5;
	/* [0x1C] I2C SCL Low Time (Fast Mode) */
	volatile uint8_t SMBnSCLLT;
	/* [0x1D] I2C Address Match Status */
	volatile uint8_t ADDMTCH_ST;
	/* [0x1E] I2C SCL High Time (Fast Mode) */
	volatile uint8_t SMBnSCLHT;
	/* [0x1F] I2C Version */
	volatile uint8_t SMBn_VER;
	/* [0x20] DMA Address Byte 1 */
	volatile uint8_t DMA_ADDR1;
	/* [0x21] DMA Address Byte 2 */
	volatile uint8_t DMA_ADDR2;
	/* [0x22] DMA Address Byte 3 */
	volatile uint8_t DMA_ADDR3;
	/* [0x23] DMA Address Byte 4 */
	volatile uint8_t DMA_ADDR4;
	/* [0x24] Data Length Byte 1 */
	volatile uint8_t DATA_LEN1;
	/* [0x25] Data Length Byte 2 */
	volatile uint8_t DATA_LEN2;
	/* [0x26] Data Counter Byte 1 */
	volatile uint8_t DATA_CNT1;
	/* [0x27] Data Counter Byte 2 */
	volatile uint8_t DATA_CNT2;
	volatile uint8_t RESERVE7[1];
	/* [0x29] Timeout Control 1 */
	volatile uint8_t TIMEOUT_CTL1;
	/* [0x2A] Timeout Control 2 */
	volatile uint8_t TIMEOUT_CTL2;
	/* [0x2B] I2C PEC Data */
	volatile uint8_t SMBnPEC;
};

/* I2C register fields */
/*--------------------------*/
/*     SMBnST fields        */
/*--------------------------*/
#define NPCM_SMBnST_XMIT                  0
#define NPCM_SMBnST_MASTER                1
#define NPCM_SMBnST_NMATCH                2
#define NPCM_SMBnST_STASTR                3
#define NPCM_SMBnST_NEGACK                4
#define NPCM_SMBnST_BER                   5
#define NPCM_SMBnST_SDAST                 6
#define NPCM_SMBnST_SLVSTP                7

/*--------------------------*/
/*     SMBnCST fields       */
/*--------------------------*/
#define NPCM_SMBnCST_BUSY                 0
#define NPCM_SMBnCST_BB                   1
#define NPCM_SMBnCST_MATCH                2
#define NPCM_SMBnCST_GCMATCH              3
#define NPCM_SMBnCST_TSDA                 4
#define NPCM_SMBnCST_TGSCL                5
#define NPCM_SMBnCST_MATCHAF              6
#define NPCM_SMBnCST_ARPMATCH             7

/*--------------------------*/
/*     SMBnCTL1 fields      */
/*--------------------------*/
#define NPCM_SMBnCTL1_START               0
#define NPCM_SMBnCTL1_STOP                1
#define NPCM_SMBnCTL1_INTEN               2
#define NPCM_SMBnCTL1_EOBINTE             3
#define NPCM_SMBnCTL1_ACK                 4
#define NPCM_SMBnCTL1_GCMEN               5
#define NPCM_SMBnCTL1_NMINTE              6
#define NPCM_SMBnCTL1_STASTRE             7
/* Written as 1 to act on the bus: a read-modify-write must not repeat them */
#define NPCM_SMBnCTL1_ACTIONS                                                                  \
	(BIT(NPCM_SMBnCTL1_START) | BIT(NPCM_SMBnCTL1_STOP) | BIT(NPCM_SMBnCTL1_ACK))

/*--------------------------*/
/*     SMBnADDR1-10 fields  */
/*--------------------------*/
#define NPCM_SMBnADDR_ADDR                0
#define NPCM_SMBnADDR_SAEN                7

/*--------------------------*/
/*    TIMEOUT_ST fields     */
/*--------------------------*/
#define NPCM_TIMEOUT_ST_T_OUTST1          0
#define NPCM_TIMEOUT_ST_T_OUTST2          1
#define NPCM_TIMEOUT_ST_T_OUTST1_EN       6
#define NPCM_TIMEOUT_ST_T_OUTST2_EN       7

/*--------------------------*/
/*     SMBnCTL2 fields      */
/*--------------------------*/
#define NPCM_SMBnCTL2_ENABLE              0
#define NPCM_SMBnCTL2_SCLFRQ60_FIELD      FIELD(1, 7)

/*--------------------------*/
/*     TIMEOUT_EN fields    */
/*--------------------------*/
#define NPCM_TIMEOUT_EN_TIMEOUT_EN        0
#define NPCM_TIMEOUT_EN_TO_CKDIV          2

/*--------------------------*/
/*     SMBnCTL3 fields      */
/*--------------------------*/
#define NPCM_SMBnCTL3_SCLFRQ87_FIELD      FIELD(0, 2)
#define NPCM_SMBnCTL3_ARPMEN              2
#define NPCM_SMBnCTL3_SLP_START           3
#define NPCM_SMBnCTL3_400K_MODE           4
#define NPCM_SMBnCTL3_SDA_LVL             6
#define NPCM_SMBnCTL3_SCL_LVL             7

/*--------------------------*/
/*      DMA_CTRL fields     */
/*--------------------------*/
#define NPCM_DMA_CTRL_DMA_INT_CLR         0
#define NPCM_DMA_CTRL_DMA_EN              1
#define NPCM_DMA_CTRL_LAST_PEC            2
#define NPCM_DMA_CTRL_DMA_STALL           3
#define NPCM_DMA_CTRL_DMA_IRQ             7

/*--------------------------*/
/*     SMBnCST2 fields      */
/*--------------------------*/
#define NPCM_SMBnCST2_MATCHA1F            0
#define NPCM_SMBnCST2_MATCHA2F            1
#define NPCM_SMBnCST2_MATCHA3F            2
#define NPCM_SMBnCST2_MATCHA4F            3
#define NPCM_SMBnCST2_MATCHA5F            4
#define NPCM_SMBnCST2_MATCHA6F            5
#define NPCM_SMBnCST2_MATCHA7F            6
#define NPCM_SMBnCST2_INTSTS              7

/*--------------------------*/
/*     SMBnCST3 fields      */
/*--------------------------*/
#define NPCM_SMBnCST3_MATCHA8F            0
#define NPCM_SMBnCST3_MATCHA9F            1
#define NPCM_SMBnCST3_MATCHA10F           2
#define NPCM_SMBnCST3_EO_BUSY             7

#define NPCM_IS_BIT_SET(reg, bit)        ((((reg) >> (bit)) & 0x1) != 0)

#define GET_POS_FIELD(pos, size)    pos
#define GET_SIZE_FIELD(pos, size)   size
#define FIELD_POS(field)            GET_POS_##field
#define FIELD_SIZE(field)           GET_SIZE_##field

#define SET_FIELD(reg, field, value) \
	_SET_FIELD_(reg, FIELD_POS(field), FIELD_SIZE(field), value)
#define _SET_FIELD_(reg, f_pos, f_size, value) \
	((reg) = ((reg) & (~(((1 << (f_size))-1) << (f_pos)))) \
			| ((value) << (f_pos)))

/* Size of the DMA buffers, and so the longest write or read of a transaction */
#define I2C_MAX_TX_SIZE 256
#define I2C_MAX_RX_SIZE 256

/* Most writes a transaction can hold, each one after the first with a repeated START */
#define I2C_MAX_TX_WRITES 4
/* The DMA needs a word aligned buffer */
#define I2C_DMA_ADDR_ALIGN 4

/* Longest time to wait for the module to be free */
#define I2C_WAITING_TIME K_MSEC(1000)

/* Polls of the STOP bit before giving up */
#define I2C_ABORT_RETRIES 10000
#define I2C_TARGET_NUM 10
#define I2C_RECOVER_BUS_DELAY_US 5
/* Most SCL pulses sent to make a target release SDA */
#define I2C_RECOVER_SCL_PULSES 27

/* Longest a transfer waits for another controller to release the bus (SMBus tTIMEOUT max) */
#define I2C_BUS_FREE_TIMEOUT_MS 35
/* SMBus tHIGH max: SCL and SDA high for longer than this means the bus is idle */
#define I2C_BUS_IDLE_TIME_US 50
#define I2C_BUS_IDLE_POLL_US 5

/* I2C operation state */
enum i2c_npcm_oper_state {
	I2C_NPCM_OPER_STA_IDLE,
	I2C_NPCM_OPER_STA_START,
	I2C_NPCM_OPER_STA_WRITE,
	I2C_NPCM_OPER_STA_READ,
	I2C_NPCM_OPER_STA_QUICK,
};

enum i2c_npcm_target_addrno {
	I2C_TARGET_ADDR_1,
	I2C_TARGET_ADDR_2,
	I2C_TARGET_ADDR_3,
	I2C_TARGET_ADDR_4,
	I2C_TARGET_ADDR_5,
	I2C_TARGET_ADDR_6,
	I2C_TARGET_ADDR_7,
	I2C_TARGET_ADDR_8,
	I2C_TARGET_ADDR_9,
	I2C_TARGET_ADDR_10,
};

/* Device configuration */
struct i2c_npcm_config {
	uintptr_t base;
	const struct device *clk_dev;
	uint32_t clk_id;
	uint32_t default_bitrate;
	k_timeout_t transfer_timeout;
	/* Limits of the hardware timeout detectors in ms, 0 leaves a detector off */
	uint8_t scl_low_timeout_ms;
	uint8_t transaction_timeout_ms;
	const struct pinctrl_dev_config *pcfg;
};

#ifdef CONFIG_DCACHE_LINE_SIZE
#define I2C_DMA_BUF_ALIGN CONFIG_DCACHE_LINE_SIZE
#else
#define I2C_DMA_BUF_ALIGN 32
#endif

BUILD_ASSERT((I2C_MAX_RX_SIZE % I2C_DMA_BUF_ALIGN) == 0 &&
	     (I2C_MAX_TX_SIZE % I2C_DMA_BUF_ALIGN) == 0,
	     "I2C DMA buffers must be a multiple of the D-cache line size");

/* DMA buffers own whole cache lines so invalidating them never drops other fields */
struct i2c_npcm_data {
	uint8_t rx_buf[I2C_MAX_RX_SIZE] __aligned(I2C_DMA_BUF_ALIGN);
	uint8_t tx_buf[I2C_MAX_TX_SIZE] __aligned(I2C_DMA_BUF_ALIGN);
#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
	/* A target is served while a controller transfer waits for the bus or its data */
	uint8_t target_rx_buf[I2C_MAX_RX_SIZE] __aligned(I2C_DMA_BUF_ALIGN);
	uint8_t target_tx_buf[I2C_MAX_TX_SIZE] __aligned(I2C_DMA_BUF_ALIGN);
#endif
	struct k_sem lock_sem; /* taken for the time of a transfer */
	struct k_sem sync_sem; /* given at the end of a transaction */
	enum i2c_npcm_oper_state ctrl_oper_state;
	enum i2c_npcm_oper_state target_oper_state;
	uint32_t bitrate;
	uint32_t source_clk;
	uint16_t rx_cnt;
	uint16_t tx_cnt; /* length of the current write */
	uint16_t tx_off; /* offset of the current write in tx_buf */
	uint16_t tx_len[I2C_MAX_TX_WRITES];
	uint8_t tx_num; /* writes in the transaction */
	uint8_t tx_idx; /* current write */
	uint8_t dev_addr; /* device address (8 bits) */
	uint8_t *rx_msg_buf;
	int err_code;
	bool lost_bus; /* the pending controller transfer lost arbitration */
	struct i2c_target_config *target_cfg[I2C_TARGET_NUM];
	enum i2c_npcm_target_addrno match_addr_no;
};

#define I2C_INSTANCE(dev) ((struct i2c_reg *)((const struct i2c_npcm_config *)(dev)->config)->base)

/* Only as controller, or to become controller */
static inline void i2c_npcm_start(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	inst->SMBnCTL1 = (inst->SMBnCTL1 & ~NPCM_SMBnCTL1_ACTIONS) | BIT(NPCM_SMBnCTL1_START);
}

static inline void i2c_npcm_stop(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	inst->SMBnCTL1 = (inst->SMBnCTL1 & ~NPCM_SMBnCTL1_ACTIONS) | BIT(NPCM_SMBnCTL1_STOP);
}

static inline void i2c_npcm_enable_stall(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	inst->SMBnCTL1 = (inst->SMBnCTL1 & ~NPCM_SMBnCTL1_ACTIONS) | BIT(NPCM_SMBnCTL1_STASTRE);
}

static inline void i2c_npcm_disable_stall(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	inst->SMBnCTL1 = inst->SMBnCTL1 & ~(NPCM_SMBnCTL1_ACTIONS | BIT(NPCM_SMBnCTL1_STASTRE));
}

static inline void i2c_npcm_nack(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	inst->SMBnCTL1 = (inst->SMBnCTL1 & ~NPCM_SMBnCTL1_ACTIONS) | BIT(NPCM_SMBnCTL1_ACK);
}

static void i2c_npcm_start_dma(const struct device *dev, uint32_t addr, uint16_t len)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	inst->DMA_ADDR1 = (uint8_t)addr;
	inst->DMA_ADDR2 = (uint8_t)(addr >> 8);
	inst->DMA_ADDR3 = (uint8_t)(addr >> 16);
	inst->DMA_ADDR4 = (uint8_t)(addr >> 24);

	inst->DATA_LEN1 = (uint8_t)len;
	inst->DATA_LEN2 = (uint8_t)(len >> 8);

	inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_INT_CLR);
	inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_EN);
}

/* NACK the last byte the DMA receives */
static void i2c_npcm_dma_lastbyte(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	inst->DMA_CTRL = (inst->DMA_CTRL & ~BIT(NPCM_DMA_CTRL_DMA_INT_CLR)) |
			 BIT(NPCM_DMA_CTRL_LAST_PEC);
}

#define NPCM_TIMEOUT_ST_ALL (BIT(NPCM_TIMEOUT_ST_T_OUTST1) | BIT(NPCM_TIMEOUT_ST_T_OUTST2))
#define NPCM_TIMEOUT_ST_EN_ALL                                                                 \
	(BIT(NPCM_TIMEOUT_ST_T_OUTST1_EN) | BIT(NPCM_TIMEOUT_ST_T_OUTST2_EN))

#define NPCM_TO_CKDIV_MIN 0x03U
#define NPCM_TO_CKDIV_MAX 0x3FU

static bool i2c_npcm_hw_timeout_used(const struct device *dev)
{
	const struct i2c_npcm_config *const config = dev->config;

	return config->scl_low_timeout_ms != 0U || config->transaction_timeout_ms != 0U;
}

/* Convert a time in ms to timeout clock ticks of source / ((ckdiv + 1) * 1000) Hz */
static uint8_t i2c_npcm_hw_timeout_ticks(uint32_t ms, uint32_t source_clk, uint32_t ckdiv)
{
	uint64_t ticks = (uint64_t)ms * source_clk / ((ckdiv + 1) * 1000ULL * 1000ULL);

	return min(ticks, UINT8_MAX);
}

/* TO_CKDIV may only be written while the module is disabled */
static int i2c_npcm_hw_timeout_init(const struct device *dev)
{
	const struct i2c_npcm_config *const config = dev->config;
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;
	uint32_t ckdiv;

	if (data->source_clk < (NPCM_TO_CKDIV_MIN + 1U) * 1000000U) {
		LOG_ERR("%s: no HW timeout divider for %u Hz", dev->name, data->source_clk);
		return -ERANGE;
	}

	/*
	 * TO_CKDIV only reaches a 1 kHz timeout clock up to 64 MHz. Above that the
	 * timeout clock runs faster, so scale the tick counts to keep the
	 * configured times in ms.
	 */
	ckdiv = min(data->source_clk / 1000000U - 1U, NPCM_TO_CKDIV_MAX);

	inst->TIMEOUT_EN = ckdiv << NPCM_TIMEOUT_EN_TO_CKDIV;
	if (config->transaction_timeout_ms != 0U) {
		inst->TIMEOUT_CTL1 = i2c_npcm_hw_timeout_ticks(config->transaction_timeout_ms,
							       data->source_clk, ckdiv);
	}
	if (config->scl_low_timeout_ms != 0U) {
		inst->TIMEOUT_CTL2 = i2c_npcm_hw_timeout_ticks(config->scl_low_timeout_ms,
							       data->source_clk, ckdiv);
	}

	return 0;
}

/* T_OUTSTx are write-1-to-clear and share the register with their enables */
static void i2c_npcm_hw_timeout_arm(const struct device *dev)
{
	const struct i2c_npcm_config *const config = dev->config;
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	uint8_t enables = 0U;

	if (config->scl_low_timeout_ms != 0U) {
		enables |= BIT(NPCM_TIMEOUT_ST_T_OUTST1_EN);
	}
	if (config->transaction_timeout_ms != 0U) {
		enables |= BIT(NPCM_TIMEOUT_ST_T_OUTST2_EN);
	}

	inst->TIMEOUT_ST = enables | NPCM_TIMEOUT_ST_ALL;
	inst->TIMEOUT_EN |= BIT(NPCM_TIMEOUT_EN_TIMEOUT_EN);
}

static void i2c_npcm_reset_module(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;
	uint32_t ctl1_tmp;
	uint32_t timeout_en_tmp;
	uint8_t timeout_st_en;

	ctl1_tmp = inst->SMBnCTL1;
	timeout_en_tmp = inst->TIMEOUT_EN;
	timeout_st_en = inst->TIMEOUT_ST & NPCM_TIMEOUT_ST_EN_ALL;

	/* Disable and then Enable I2C module */
	inst->SMBnCTL2 &= ~BIT(NPCM_SMBnCTL2_ENABLE);
	/* TO_CKDIV is written while disabled, TIMEOUT_EN only sticks once enabled */
	inst->TIMEOUT_EN = timeout_en_tmp & ~BIT(NPCM_TIMEOUT_EN_TIMEOUT_EN);
	inst->SMBnCTL2 |= BIT(NPCM_SMBnCTL2_ENABLE);

	inst->SMBnCTL1 = (ctl1_tmp & (BIT(NPCM_SMBnCTL1_INTEN) | BIT(NPCM_SMBnCTL1_EOBINTE) |
				      BIT(NPCM_SMBnCTL1_GCMEN) | BIT(NPCM_SMBnCTL1_NMINTE)));
	inst->TIMEOUT_ST = timeout_st_en | NPCM_TIMEOUT_ST_ALL;
	inst->TIMEOUT_EN = timeout_en_tmp;

	data->ctrl_oper_state = I2C_NPCM_OPER_STA_IDLE;
}

static void i2c_npcm_conf_target(const struct device *dev, int index, uint8_t value)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	switch (index) {
	case 0:
		inst->SMBnADDR1 = value;
		break;
	case 1:
		inst->SMBnADDR2 = value;
		break;
	case 2:
		inst->SMBnADDR3 = value;
		break;
	case 3:
		inst->SMBnADDR4 = value;
		break;
	case 4:
		inst->SMBnADDR5 = value;
		break;
	case 5:
		inst->SMBnADDR6 = value;
		break;
	case 6:
		inst->SMBnADDR7 = value;
		break;
	case 7:
		inst->SMBnADDR8 = value;
		break;
	case 8:
		inst->SMBnADDR9 = value;
		break;
	case 9:
		inst->SMBnADDR10 = value;
		break;
	default:
		break;
	}
}

static void i2c_npcm_set_target_addr(const struct device *dev, int index, uint8_t target_addr)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	i2c_npcm_conf_target(dev, index, (target_addr | BIT(NPCM_SMBnADDR_SAEN)));

	/* Enable I2C address match interrupt */
	if ((inst->SMBnCTL1 & BIT(NPCM_SMBnCTL1_NMINTE)) == 0) {
		inst->SMBnCTL1 |= BIT(NPCM_SMBnCTL1_NMINTE);
	}
}

/* Disable/enable the module (drops any transfer) and keep serving as a target */
static void i2c_npcm_reset_keep_targets(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;
	bool registered = false;
	int i;

	i2c_npcm_reset_module(dev);
	/* also clears a DMA_EN left from the dropped transaction */
	inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_INT_CLR);
	inst->SMBnST = 0xFF;

	for (i = 0; i < I2C_TARGET_NUM; i++) {
		if (data->target_cfg[i] != NULL) {
			registered = true;
			i2c_npcm_set_target_addr(dev, i, data->target_cfg[i]->address);
		}
	}
	data->target_oper_state = registered ? I2C_NPCM_OPER_STA_START : I2C_NPCM_OPER_STA_IDLE;
}

static void i2c_npcm_abort_data(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	uint16_t retries = I2C_ABORT_RETRIES;

	/* Generate a STOP condition */
	i2c_npcm_stop(dev);

	/* Clear NEGACK, STASTR and BER bits */
	inst->SMBnST = (BIT(NPCM_SMBnST_STASTR) |
			BIT(NPCM_SMBnST_NEGACK) |
			BIT(NPCM_SMBnST_BER));

	/* Wait till STOP condition is generated */
	while (--retries > 0) {
		if ((inst->SMBnCTL1 & BIT(NPCM_SMBnCTL1_STOP)) == 0x00) {
			break;
		}
	}

	/* Clear BB (BUS BUSY) bit */
	inst->SMBnCST = BIT(NPCM_SMBnCST_BB);
}

static uint16_t i2c_npcm_get_dma_cnt(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);

	return ((uint16_t)inst->DATA_CNT1 << 8) + inst->DATA_CNT2;
}

static int i2c_npcm_set_baudrate(const struct device *dev, uint32_t bus_freq)
{
	uint32_t reg_tmp;
	int ret;
	const struct i2c_npcm_config *const config = dev->config;
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;

	ret = clock_control_get_rate(config->clk_dev, (clock_control_subsys_t)config->clk_id,
				     &data->source_clk);
	if (ret < 0) {
		LOG_ERR("%s: get clock rate failed (%d)", dev->name, ret);
		return ret;
	}

	LOG_DBG("%s: clock source %u Hz", dev->name, data->source_clk);

	reg_tmp = data->source_clk / (bus_freq * 4);

	if (bus_freq < 400000) {
		reg_tmp = clamp(reg_tmp, 8U, 511U);

		/* Disable fast mode and fast mode plus */
		inst->SMBnCTL3 &= ~BIT(NPCM_SMBnCTL3_400K_MODE);
		SET_FIELD(inst->SMBnCTL2, NPCM_SMBnCTL2_SCLFRQ60_FIELD, reg_tmp & 0x7f);
		SET_FIELD(inst->SMBnCTL3, NPCM_SMBnCTL3_SCLFRQ87_FIELD, reg_tmp >> 7);
	} else {
		reg_tmp = clamp(reg_tmp, 5U, 255U);

		/* Enable fast mode and fast mode plus */
		inst->SMBnCTL3 |= BIT(NPCM_SMBnCTL3_400K_MODE);
		SET_FIELD(inst->SMBnCTL2, NPCM_SMBnCTL2_SCLFRQ60_FIELD, 0);
		SET_FIELD(inst->SMBnCTL3, NPCM_SMBnCTL3_SCLFRQ87_FIELD, 0);
		inst->SMBnSCLHT = reg_tmp - 3;
		inst->SMBnSCLLT = reg_tmp - 1;
	}

	/* Hold time in clock cycles, 17 is 360 ns at 48 MHz */
	if (data->source_clk >= 40000000) {
		inst->SMBnCTL4 = 17;
	} else if (data->source_clk >= 20000000) {
		inst->SMBnCTL4 = 9;
	} else {
		inst->SMBnCTL4 = 7;
	}

	return 0;
}

static void i2c_npcm_notify(const struct device *dev, int error)
{
	struct i2c_npcm_data *const data = dev->data;

	data->ctrl_oper_state = I2C_NPCM_OPER_STA_IDLE;
	data->err_code = error;

	k_sem_give(&data->sync_sem);
}

static int i2c_npcm_wait_completion(const struct device *dev)
{
	const struct i2c_npcm_config *const config = dev->config;
	struct i2c_npcm_data *const data = dev->data;

	if (k_sem_take(&data->sync_sem, config->transfer_timeout) != 0) {
		/* The interrupt handler uses the module and the state that are reset here */
		unsigned int key = irq_lock();

		i2c_npcm_reset_keep_targets(dev);
		data->err_code = -ETIMEDOUT;
		irq_unlock(key);
	}

	return data->err_code;
}

static int i2c_npcm_mutex_lock(const struct device *dev, k_timeout_t timeout)
{
	struct i2c_npcm_data *const data = dev->data;

	/* target (un)register may be called from a target callback in ISR */
	if (k_is_in_isr()) {
		timeout = K_NO_WAIT;
	}

	return k_sem_take(&data->lock_sem, timeout);
}

static void i2c_npcm_mutex_unlock(const struct device *dev)
{
	struct i2c_npcm_data *const data = dev->data;

	k_sem_give(&data->lock_sem);
}

/* Select the next write of the transaction, return false when there is none */
static bool i2c_npcm_ctrl_next_write(const struct device *dev)
{
	struct i2c_npcm_data *const data = dev->data;

	if (data->tx_idx + 1 >= data->tx_num) {
		return false;
	}

	data->tx_off += ROUND_UP(data->tx_cnt, I2C_DMA_ADDR_ALIGN);
	data->tx_idx++;
	data->tx_cnt = data->tx_len[data->tx_idx];

	return true;
}

static void i2c_npcm_ctrl_isr(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;

	/* NACK occurred */
	if ((inst->SMBnST & BIT(NPCM_SMBnST_NEGACK)) != 0) {
		i2c_npcm_abort_data(dev);
		/* Clear DMA flag */
		inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_INT_CLR);
		data->ctrl_oper_state = I2C_NPCM_OPER_STA_IDLE;
		i2c_npcm_notify(dev, -ENXIO);
		return;
	}

	/* BUS ERROR occurred */
	if ((inst->SMBnST & BIT(NPCM_SMBnST_BER)) != 0) {
		i2c_npcm_abort_data(dev);
		/* also clears the DMA state of the dropped transfer */
		i2c_npcm_reset_keep_targets(dev);
		i2c_npcm_notify(dev, -EAGAIN);
		return;
	}

	/* SDA status is set - transmit or receive */
	if ((inst->SMBnST & BIT(NPCM_SMBnST_SDAST)) != 0) {
		if (data->ctrl_oper_state == I2C_NPCM_OPER_STA_START) {
			if (data->tx_cnt == 0 && data->rx_cnt == 0) {
				/* Quick command (SMBUS protocol) */
				data->ctrl_oper_state = I2C_NPCM_OPER_STA_QUICK;
				i2c_npcm_enable_stall(dev);
				/* quick read or quick write is determined by address */
				inst->SMBnSDA = data->dev_addr;
			} else if (data->tx_cnt == 0 && data->rx_cnt > 0) {
				/* receive mode */
				data->ctrl_oper_state = I2C_NPCM_OPER_STA_READ;
				i2c_npcm_enable_stall(dev);
				/* send read address */
				inst->SMBnSDA = data->dev_addr | 0x1;
			} else if (data->tx_cnt > 0) {
				/* transmit mode */
				data->ctrl_oper_state = I2C_NPCM_OPER_STA_WRITE;
				/* send write address */
				inst->SMBnSDA = data->dev_addr & 0xFE;
			}
		} else if (data->ctrl_oper_state == I2C_NPCM_OPER_STA_WRITE) {
			/* Set DMA register to send data */
			uint8_t *tx_buf = data->tx_buf + data->tx_off;

			sys_cache_data_flush_range((void *)tx_buf, data->tx_cnt);
			i2c_npcm_start_dma(dev, (uint32_t)tx_buf, data->tx_cnt);
		} else {
			/* Error */
		}
	}

	/* stall occurred */
	if ((inst->SMBnST & BIT(NPCM_SMBnST_STASTR)) != 0) {
		if (data->ctrl_oper_state == I2C_NPCM_OPER_STA_READ) {
			/* Set DMA register to read data */
			sys_cache_data_invd_range(data->rx_buf, data->rx_cnt);
			i2c_npcm_dma_lastbyte(dev);
			i2c_npcm_start_dma(dev, (uint32_t)data->rx_buf, data->rx_cnt);
		} else if (data->ctrl_oper_state == I2C_NPCM_OPER_STA_QUICK) {
			i2c_npcm_stop(dev);
			data->ctrl_oper_state = I2C_NPCM_OPER_STA_IDLE;
			i2c_npcm_notify(dev, 0);
		} else {
			/* error */
		}

		i2c_npcm_disable_stall(dev);
		/* clear STASTR flag */
		inst->SMBnST = BIT(NPCM_SMBnST_STASTR);
	}

	/* DMA IRQ occurred */
	if ((inst->DMA_CTRL & BIT(NPCM_DMA_CTRL_DMA_IRQ)) != 0) {
		if (data->ctrl_oper_state == I2C_NPCM_OPER_STA_WRITE) {
			/* Transmit mode */
			if (i2c_npcm_ctrl_next_write(dev)) {
				/* Repeated START, SDAST asks for the data after the address */
				i2c_npcm_start(dev);
				inst->SMBnSDA = data->dev_addr & 0xFE;
			} else if (data->rx_cnt == 0) {
				/* no need to receive data */
				i2c_npcm_stop(dev);
				data->ctrl_oper_state = I2C_NPCM_OPER_STA_IDLE;
				i2c_npcm_notify(dev, 0);
			} else {
				data->ctrl_oper_state = I2C_NPCM_OPER_STA_READ;
				i2c_npcm_enable_stall(dev);
				i2c_npcm_start(dev);
				inst->SMBnSDA = (data->dev_addr | 0x1);
			}
		} else {
			/* received mode */
			i2c_npcm_stop(dev);
			data->ctrl_oper_state = I2C_NPCM_OPER_STA_IDLE;
			data->rx_cnt = i2c_npcm_get_dma_cnt(dev);
			sys_cache_data_invd_range(data->rx_buf, data->rx_cnt);
			i2c_npcm_notify(dev, 0);
		}
		/* Clear DMA flag */
		inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_INT_CLR);
	}
}

/*
 * A target with buffer callbacks moves its data by DMA. The byte callbacks are
 * served one byte per interrupt, without DMA.
 */
#ifdef CONFIG_I2C_TARGET_BUFFER_MODE
static bool i2c_npcm_target_rx_dma(const struct i2c_target_config *cfg)
{
	return cfg->callbacks->buf_write_received != NULL;
}

static bool i2c_npcm_target_tx_dma(const struct i2c_target_config *cfg)
{
	return cfg->callbacks->buf_read_requested != NULL;
}

static void i2c_npcm_target_buf_received(struct i2c_target_config *cfg, uint8_t *buf,
					 uint16_t len)
{
	/* A write without data, such as a bus scan, has nothing to hand over */
	if (len == 0) {
		return;
	}

	cfg->callbacks->buf_write_received(cfg, buf, len);
}

/* Start receiving the data of a write to the target */
static void i2c_npcm_target_rx_start(const struct device *dev)
{
	struct i2c_npcm_data *const data = dev->data;

	sys_cache_data_invd_range(data->target_rx_buf, sizeof(data->target_rx_buf));
	i2c_npcm_start_dma(dev, (uint32_t)data->target_rx_buf, sizeof(data->target_rx_buf));
}

/* Hand the bytes the DMA has received so far to the application */
static void i2c_npcm_target_rx_deliver(const struct device *dev, struct i2c_target_config *cfg)
{
	struct i2c_npcm_data *const data = dev->data;

	sys_cache_data_invd_range(data->target_rx_buf, sizeof(data->target_rx_buf));
	i2c_npcm_target_buf_received(cfg, data->target_rx_buf, i2c_npcm_get_dma_cnt(dev));
}

/* Start sending the data of the application, return the number of bytes */
static uint16_t i2c_npcm_target_tx_start(const struct device *dev, struct i2c_target_config *cfg)
{
	struct i2c_npcm_data *const data = dev->data;
	uint8_t *ptr = NULL;
	uint32_t buf_len = 0;
	uint16_t len;

	if (cfg->callbacks->buf_read_requested(cfg, &ptr, &buf_len) != 0 || ptr == NULL) {
		return 0;
	}
	/* The DMA needs a word aligned buffer that outlives the callback */
	len = min(buf_len, sizeof(data->target_tx_buf));
	if (len != 0) {
		memcpy(data->target_tx_buf, ptr, len);
		sys_cache_data_flush_range((void *)data->target_tx_buf, len);
		i2c_npcm_start_dma(dev, (uint32_t)data->target_tx_buf, len);
	}

	return len;
}
#else
static inline bool i2c_npcm_target_rx_dma(const struct i2c_target_config *cfg)
{
	ARG_UNUSED(cfg);

	return false;
}

static inline bool i2c_npcm_target_tx_dma(const struct i2c_target_config *cfg)
{
	ARG_UNUSED(cfg);

	return false;
}

static inline void i2c_npcm_target_buf_received(struct i2c_target_config *cfg, uint8_t *buf,
						uint16_t len)
{
	ARG_UNUSED(cfg);
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
}

static inline void i2c_npcm_target_rx_start(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static inline void i2c_npcm_target_rx_deliver(const struct device *dev,
					      struct i2c_target_config *cfg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cfg);
}

static inline uint16_t i2c_npcm_target_tx_start(const struct device *dev,
						struct i2c_target_config *cfg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cfg);

	return 0;
}
#endif

static void i2c_npcm_target_stop(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;
	struct i2c_target_config *cfg = data->target_cfg[data->match_addr_no];
	const struct i2c_target_callbacks *target_cb = (cfg != NULL) ? cfg->callbacks : NULL;
	bool active = data->target_oper_state != I2C_NPCM_OPER_STA_IDLE;

	if (target_cb != NULL && data->target_oper_state == I2C_NPCM_OPER_STA_READ &&
	    i2c_npcm_target_rx_dma(cfg)) {
		i2c_npcm_target_rx_deliver(dev, cfg);
	}
	/* The transfer is over, so the stop callback may unregister the target */
	data->target_oper_state = I2C_NPCM_OPER_STA_START;
	if (target_cb != NULL && active) {
		target_cb->stop(cfg);
	}
	/* clear STOP flag */
	inst->SMBnST = BIT(NPCM_SMBnST_SLVSTP);
}

/* An address match ends the previous transaction: by a STOP or by a repeated START */
static void i2c_npcm_target_end_previous(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;
	struct i2c_target_config *cfg = data->target_cfg[data->match_addr_no];

	if ((inst->SMBnST & BIT(NPCM_SMBnST_SLVSTP)) != 0) {
		/*
		 * The bus is stalled until NMATCH is cleared, so this STOP is
		 * older than the address match.
		 */
		i2c_npcm_target_stop(dev);
	} else if (data->target_oper_state == I2C_NPCM_OPER_STA_READ && cfg != NULL &&
		   i2c_npcm_target_rx_dma(cfg)) {
		i2c_npcm_target_rx_deliver(dev, cfg);
	}
}

static void i2c_npcm_target_isr(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;
	uint8_t overflow_data;

	/* NACK occurred */
	if ((inst->SMBnST & BIT(NPCM_SMBnST_NEGACK)) != 0) {
		inst->SMBnST = BIT(NPCM_SMBnST_NEGACK);
	}

	/* BUS ERROR occurred */
	if ((inst->SMBnST & BIT(NPCM_SMBnST_BER)) != 0) {
		if (data->target_oper_state != I2C_NPCM_OPER_STA_QUICK) {
			LOG_ERR("target: bus error");
		}
		data->target_oper_state = I2C_NPCM_OPER_STA_START;
		/* clear BER */
		inst->SMBnST = BIT(NPCM_SMBnST_BER);
		i2c_npcm_reset_module(dev);
	}

	/* DMA IRQ occurred */
	if ((inst->DMA_CTRL & BIT(NPCM_DMA_CTRL_DMA_IRQ)) != 0) {
		if (data->target_oper_state == I2C_NPCM_OPER_STA_READ) {
			/* The buffer is full: NACK, SDAST follows for the byte that did not fit */
			i2c_npcm_nack(dev);
		}
		/* clear DMA flag */
		inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_INT_CLR);
	}

	/* Address match occurred */
	if ((inst->SMBnST & BIT(NPCM_SMBnST_NMATCH)) != 0) {
		uint8_t i = 0;
		const struct i2c_target_callbacks *target_cb;

		/* Uses the address of the previous match */
		i2c_npcm_target_end_previous(dev);

		if ((inst->SMBnCST2 & BIT(NPCM_SMBnCST2_MATCHA1F)) != 0) {
			i = I2C_TARGET_ADDR_1;
		} else if ((inst->SMBnCST2 & BIT(NPCM_SMBnCST2_MATCHA2F)) != 0) {
			i = I2C_TARGET_ADDR_2;
		} else if ((inst->SMBnCST2 & BIT(NPCM_SMBnCST2_MATCHA3F)) != 0) {
			i = I2C_TARGET_ADDR_3;
		} else if ((inst->SMBnCST2 & BIT(NPCM_SMBnCST2_MATCHA4F)) != 0) {
			i = I2C_TARGET_ADDR_4;
		} else if ((inst->SMBnCST2 & BIT(NPCM_SMBnCST2_MATCHA5F)) != 0) {
			i = I2C_TARGET_ADDR_5;
		} else if ((inst->SMBnCST2 & BIT(NPCM_SMBnCST2_MATCHA6F)) != 0) {
			i = I2C_TARGET_ADDR_6;
		} else if ((inst->SMBnCST2 & BIT(NPCM_SMBnCST2_MATCHA7F)) != 0) {
			i = I2C_TARGET_ADDR_7;
		} else if ((inst->SMBnCST3 & BIT(NPCM_SMBnCST3_MATCHA8F)) != 0) {
			i = I2C_TARGET_ADDR_8;
		} else if ((inst->SMBnCST3 & BIT(NPCM_SMBnCST3_MATCHA9F)) != 0) {
			i = I2C_TARGET_ADDR_9;
		} else if ((inst->SMBnCST3 & BIT(NPCM_SMBnCST3_MATCHA10F)) != 0) {
			i = I2C_TARGET_ADDR_10;
		}

		data->match_addr_no = i;

		if (data->target_cfg[i] == NULL) {
			/*
			 * The target was unregistered (possibly from one of its
			 * own callbacks) while a match was pending: don't serve it.
			 */
			if ((inst->SMBnST & BIT(NPCM_SMBnST_XMIT)) != 0) {
				data->target_oper_state = I2C_NPCM_OPER_STA_QUICK;
			} else {
				data->target_oper_state = I2C_NPCM_OPER_STA_IDLE;
				i2c_npcm_nack(dev);
			}
		} else if ((inst->SMBnST & BIT(NPCM_SMBnST_XMIT)) != 0) {
			target_cb = data->target_cfg[i]->callbacks;
			/* target received Read-Address */
			if (i2c_npcm_target_tx_dma(data->target_cfg[i])) {
				data->target_oper_state = I2C_NPCM_OPER_STA_WRITE;
				if (i2c_npcm_target_tx_start(dev, data->target_cfg[i]) == 0) {
					/* target has no data to send */
					data->target_oper_state = I2C_NPCM_OPER_STA_QUICK;
				}
			} else {
				uint8_t val = 0xFF;

				/* SDAST does not interrupt while DMA_EN is set */
				inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_INT_CLR);
				if (target_cb->read_requested(data->target_cfg[i], &val) == 0) {
					data->target_oper_state = I2C_NPCM_OPER_STA_WRITE;
				} else {
					/* target has no data to send */
					data->target_oper_state = I2C_NPCM_OPER_STA_QUICK;
					val = 0xFF;
				}
				/* First byte, SDAST asks for each of the following ones */
				inst->SMBnSDA = val;
			}
		} else {
			target_cb = data->target_cfg[i]->callbacks;
			/* target received Write-Address */
			data->target_oper_state = I2C_NPCM_OPER_STA_READ;
			if (i2c_npcm_target_rx_dma(data->target_cfg[i])) {
				i2c_npcm_target_rx_start(dev);
				target_cb->write_requested(data->target_cfg[i]);
			} else {
				/* SDAST does not interrupt while DMA_EN is set */
				inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_INT_CLR);
				if (target_cb->write_requested(data->target_cfg[i]) != 0) {
					/* target takes no data: NACK the first byte */
					i2c_npcm_nack(dev);
					data->target_oper_state = I2C_NPCM_OPER_STA_QUICK;
				}
			}
		}
		/* Clear address match bit & SDA pull high */
		inst->SMBnST = BIT(NPCM_SMBnST_NMATCH);
	}

	/* SDA status is set - transmit or receive */
	/*
	 * A START pending as controller is generated right after the STOP that
	 * ends a target write, so MASTER and SDAST can be set by the time the
	 * target STOP is handled. That SDAST asks for the controller address
	 * byte: leave it to the controller handler, or it is taken for a target
	 * overflow and a stale SMBnSDA byte is appended to the received data.
	 */
	if ((inst->SMBnST & (BIT(NPCM_SMBnST_SDAST) | BIT(NPCM_SMBnST_MASTER))) ==
	    BIT(NPCM_SMBnST_SDAST)) {
		struct i2c_target_config *cfg = data->target_cfg[data->match_addr_no];
		const struct i2c_target_callbacks *target_cb =
			(cfg != NULL) ? cfg->callbacks : NULL;

		if (target_cb == NULL) {
			/* No registered target: drain or pad the byte */
			if ((inst->SMBnST & BIT(NPCM_SMBnST_XMIT)) != 0) {
				inst->SMBnSDA = 0xFF;
			} else {
				overflow_data = inst->SMBnSDA;
			}
		} else if (data->target_oper_state == I2C_NPCM_OPER_STA_READ &&
			   i2c_npcm_target_rx_dma(cfg)) {
			/* The DMA buffer is full */
			overflow_data = inst->SMBnSDA;
			i2c_npcm_target_rx_deliver(dev, cfg);
			i2c_npcm_target_buf_received(cfg, &overflow_data, 1);
			data->target_oper_state = I2C_NPCM_OPER_STA_START;
		} else if (data->target_oper_state == I2C_NPCM_OPER_STA_READ) {
			/*
			 * Reading SMBnSDA releases SCL, and the byte in it is
			 * already ACKed: a NACK is for the byte that follows.
			 */
			overflow_data = inst->SMBnSDA;
			if (target_cb->write_received(cfg, overflow_data) != 0) {
				i2c_npcm_nack(dev);
				data->target_oper_state = I2C_NPCM_OPER_STA_QUICK;
			}
		} else if (data->target_oper_state == I2C_NPCM_OPER_STA_WRITE &&
			   !i2c_npcm_target_tx_dma(cfg) &&
			   (inst->SMBnST & BIT(NPCM_SMBnST_XMIT))) {
			/* The controller ACKed the last byte and clocks the next one */
			if (target_cb->read_processed(cfg, &overflow_data) != 0) {
				/* target has no more data to send */
				data->target_oper_state = I2C_NPCM_OPER_STA_QUICK;
				overflow_data = 0xFF;
			}
			inst->SMBnSDA = overflow_data;
		} else if ((inst->SMBnST & BIT(NPCM_SMBnST_XMIT)) != 0) {
			/* No data left to send */
			inst->SMBnSDA = 0xFF;
		} else {
			/* SDAST in receive mode is only cleared by reading SMBnSDA */
			overflow_data = inst->SMBnSDA;
			if (data->target_oper_state == I2C_NPCM_OPER_STA_QUICK) {
				/* The NACK is sent once: keep refusing the data */
				i2c_npcm_nack(dev);
			}
		}
	}

	/* Target STOP occurred */
	if ((inst->SMBnST & BIT(NPCM_SMBnST_SLVSTP)) != 0) {
		i2c_npcm_target_stop(dev);
	}
}

static int i2c_npcm_target_register(const struct device *dev,
				      struct i2c_target_config *cfg)
{
	struct i2c_npcm_data *data = dev->data;
	int ret = 0, free_index = -1, i;

	if (cfg == NULL) {
		return -EINVAL;
	}
	if ((cfg->flags & I2C_TARGET_FLAGS_ADDR_10_BITS) != 0) {
		return -ENOTSUP;
	}
	if (i2c_npcm_mutex_lock(dev, I2C_WAITING_TIME) != 0) {
		return -EBUSY;
	}

	for (i = 0; i < I2C_TARGET_NUM; i++) {
		if (data->target_cfg[i] == NULL) {
			if (free_index == -1) {
				free_index = i;
			}
			continue;
		}

		if (data->target_cfg[i]->address == cfg->address) {
			/* already registered */
			ret = -EBUSY;
			goto exit;
		}
	}

	if (free_index == -1) {
		ret = -EBUSY;
		goto exit;
	}

	data->target_cfg[free_index] = cfg;
	if (data->target_oper_state == I2C_NPCM_OPER_STA_IDLE) {
		data->target_oper_state = I2C_NPCM_OPER_STA_START;
	}
	/* set target addr, cfg->address is 7 bit address */
	i2c_npcm_set_target_addr(dev, free_index, cfg->address);

exit:
	i2c_npcm_mutex_unlock(dev);
	return ret;
}

static int i2c_npcm_target_unregister(const struct device *dev,
					struct i2c_target_config *config)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *data = dev->data;
	int i, found_index = -1;
	unsigned int key;
	int ret = 0;

	if (i2c_npcm_mutex_lock(dev, I2C_WAITING_TIME) != 0) {
		return -EBUSY;
	}

	/* A target transfer is served by the interrupt handler, without the mutex */
	key = irq_lock();

	for (i = 0; i < I2C_TARGET_NUM; i++) {
		if (data->target_cfg[i] == NULL) {
			continue;
		}

		if (data->target_cfg[i]->address == config->address) {
			found_index = i;
			break;
		}
	}

	if (found_index == -1) {
		ret = -EINVAL;
		goto exit;
	}

	if (data->target_oper_state != I2C_NPCM_OPER_STA_START &&
	    data->target_oper_state != I2C_NPCM_OPER_STA_IDLE) {
		ret = -EBUSY;
		goto exit;
	}

	i2c_npcm_conf_target(dev, found_index, 0);
	data->target_cfg[found_index] = NULL;

	/* The other addresses, if any, keep being served */
	for (i = 0; i < I2C_TARGET_NUM; i++) {
		if (data->target_cfg[i] != NULL) {
			break;
		}
	}

	if (i == I2C_TARGET_NUM) {
		inst->SMBnCTL1 &= ~BIT(NPCM_SMBnCTL1_NMINTE);
		/* clear all interrupt status */
		inst->SMBnST = 0xFF;
		data->target_oper_state = I2C_NPCM_OPER_STA_IDLE;
	}

exit:
	irq_unlock(key);
	i2c_npcm_mutex_unlock(dev);

	return ret;
}

static bool i2c_npcm_lines_high(struct i2c_reg *const inst)
{
	return NPCM_IS_BIT_SET(inst->SMBnCTL3, NPCM_SMBnCTL3_SCL_LVL) &&
	       NPCM_IS_BIT_SET(inst->SMBnCTL3, NPCM_SMBnCTL3_SDA_LVL);
}

/*
 * SCL was held low (T_OUTST1) or a transaction did not reach STOP
 * (T_OUTST2) in time. The detector does not touch the bus, so the
 * module has to be reset to release SCL/SDA, which also drops any
 * transaction it was part of.
 */
static void i2c_npcm_hw_timeout_recover(const struct device *dev, uint8_t expired)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;
	bool ctrl_pending = data->ctrl_oper_state != I2C_NPCM_OPER_STA_IDLE;
	/* still waiting for the bus: nothing was sent, so it can be retried */
	bool ctrl_no_start = data->ctrl_oper_state == I2C_NPCM_OPER_STA_START;

	/*
	 * The cycle detector counts from a START and is not always stopped by
	 * the STOP that ended the transaction: it then expires on a free bus.
	 * Resetting the module then could drop a target transfer that is
	 * about to start, so only clear the status when nothing uses the bus.
	 */
	if ((expired & BIT(NPCM_TIMEOUT_ST_T_OUTST1)) == 0 &&
	    (inst->SMBnCST & BIT(NPCM_SMBnCST_BB)) == 0 && i2c_npcm_lines_high(inst) &&
	    (inst->SMBnST & BIT(NPCM_SMBnST_MASTER)) == 0 &&
	    !ctrl_pending &&
	    data->target_oper_state != I2C_NPCM_OPER_STA_READ &&
	    data->target_oper_state != I2C_NPCM_OPER_STA_WRITE &&
	    data->target_oper_state != I2C_NPCM_OPER_STA_QUICK) {
		inst->TIMEOUT_ST =
			(inst->TIMEOUT_ST & NPCM_TIMEOUT_ST_EN_ALL) | NPCM_TIMEOUT_ST_ALL;
		return;
	}

	LOG_ERR("%s: %s timeout (ST 0x%02x CST 0x%02x), resetting", dev->name,
		((expired & BIT(NPCM_TIMEOUT_ST_T_OUTST1)) != 0) ? "SCL low" : "transaction",
		inst->SMBnST, inst->SMBnCST);

	i2c_npcm_reset_keep_targets(dev);

	if (ctrl_pending) {
		data->lost_bus = ctrl_no_start;
		i2c_npcm_notify(dev, ctrl_no_start ? -EAGAIN : -ETIMEDOUT);
	}
}

static void i2c_npcm_isr(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *data = dev->data;

	if ((inst->TIMEOUT_EN & BIT(NPCM_TIMEOUT_EN_TIMEOUT_EN)) != 0) {
		uint8_t timeout_st = inst->TIMEOUT_ST;
		/* Only the detectors that the devicetree node enables */
		uint8_t expired = timeout_st & (timeout_st >> NPCM_TIMEOUT_ST_T_OUTST1_EN) &
				  NPCM_TIMEOUT_ST_ALL;

		if (expired != 0U) {
			i2c_npcm_hw_timeout_recover(dev, expired);
			return;
		}
	}

	uint8_t st = inst->SMBnST;

	/*
	 * BER while requesting or owning the bus as controller means the
	 * module lost arbitration (or saw a misplaced START/STOP); MASTER is
	 * already cleared. It keeps matching the address of the controller
	 * that won, so do not reset it here: drop the controller transfer and
	 * let a match reach the target handler. The transfer resets the module
	 * once the bus is free again.
	 */
	if ((st & BIT(NPCM_SMBnST_BER)) != 0 && (st & BIT(NPCM_SMBnST_MASTER)) == 0 &&
	    data->ctrl_oper_state != I2C_NPCM_OPER_STA_IDLE) {
		inst->SMBnST = BIT(NPCM_SMBnST_BER) | BIT(NPCM_SMBnST_NEGACK) |
			       BIT(NPCM_SMBnST_STASTR);
		inst->SMBnCTL1 &= ~(BIT(NPCM_SMBnCTL1_START) | BIT(NPCM_SMBnCTL1_STOP));
		/* also clears a DMA_EN set up for the dropped transfer */
		inst->DMA_CTRL = BIT(NPCM_DMA_CTRL_DMA_INT_CLR);
		data->lost_bus = true;
		i2c_npcm_notify(dev, -EAGAIN);
		st = inst->SMBnST;
	}

	bool target_active = data->target_oper_state == I2C_NPCM_OPER_STA_READ ||
			     data->target_oper_state == I2C_NPCM_OPER_STA_WRITE ||
			     data->target_oper_state == I2C_NPCM_OPER_STA_QUICK;

	/*
	 * A controller transfer can be requested while another controller is
	 * still addressing this module as a target. NMATCH/SLVSTP are
	 * write-1-to-clear and NMATCH stalls the bus, so they must reach the
	 * target handler even if a controller transfer is pending; otherwise
	 * the interrupt never deasserts and the CPU livelocks in this ISR.
	 */
	if ((st & BIT(NPCM_SMBnST_MASTER)) == 0 &&
	    ((st & (BIT(NPCM_SMBnST_NMATCH) | BIT(NPCM_SMBnST_SLVSTP))) != 0 || target_active)) {
		i2c_npcm_target_isr(dev);
	} else if (data->ctrl_oper_state != I2C_NPCM_OPER_STA_IDLE) {
		/* A target write may have ended right before we got the bus */
		if ((inst->SMBnST & BIT(NPCM_SMBnST_SLVSTP)) != 0) {
			i2c_npcm_target_stop(dev);
		}
		i2c_npcm_ctrl_isr(dev);
	} else {
		if (data->target_oper_state == I2C_NPCM_OPER_STA_IDLE) {
			/*
			 * No target is being served, but general call / ARP
			 * matching can still address the module. SDAST is only
			 * cleared by an SMBnSDA access, so service it here or
			 * the interrupt fires forever and the bus stays held.
			 */
			if ((inst->SMBnST & BIT(NPCM_SMBnST_SDAST)) != 0) {
				if ((inst->SMBnST & BIT(NPCM_SMBnST_XMIT)) != 0) {
					inst->SMBnSDA = 0xFF;
				} else {
					i2c_npcm_nack(dev);
					(void)inst->SMBnSDA;
				}
			}
			/* clear all interrupt status */
			inst->SMBnST = 0xFF;
		} else {
			i2c_npcm_target_isr(dev);
		}
	}
}

static int i2c_npcm_init(const struct device *dev)
{
	const struct i2c_npcm_config *const config = dev->config;
	struct i2c_npcm_data *const data = dev->data;
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	int ret;

	if (!device_is_ready(config->clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clk_dev);
		return -ENODEV;
	}

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("%s: pinctrl setup failed (%d)", dev->name, ret);
		return ret;
	}

	ret = clock_control_on(config->clk_dev, (clock_control_subsys_t)config->clk_id);
	if (ret < 0) {
		LOG_ERR("%s: turn on clock failed (%d)", dev->name, ret);
		return ret;
	}

	data->bitrate = config->default_bitrate;
	ret = i2c_npcm_set_baudrate(dev, data->bitrate);
	if (ret < 0) {
		return ret;
	}

	if (i2c_npcm_hw_timeout_used(dev)) {
		ret = i2c_npcm_hw_timeout_init(dev);
		if (ret < 0) {
			return ret;
		}
	}

	k_sem_init(&data->lock_sem, 1, 1);
	k_sem_init(&data->sync_sem, 0, 1);

	inst->SMBnCTL2 |= BIT(NPCM_SMBnCTL2_ENABLE);
	inst->SMBnCTL1 |= BIT(NPCM_SMBnCTL1_INTEN);

	if (i2c_npcm_hw_timeout_used(dev)) {
		/* a target can be addressed at any time, so the timeout stays armed */
		i2c_npcm_hw_timeout_arm(dev);
	}

	return 0;
}

static int i2c_npcm_configure(const struct device *dev, uint32_t dev_config)
{
	struct i2c_npcm_data *const data = dev->data;

	if ((dev_config & I2C_MODE_CONTROLLER) == 0) {
		return -ENOTSUP;
	}

	if ((dev_config & I2C_ADDR_10_BITS) != 0) {
		return -ENOTSUP;
	}

	switch (I2C_SPEED_GET(dev_config)) {
	case I2C_SPEED_STANDARD:
		/* 100 Kbit/s */
		data->bitrate = I2C_BITRATE_STANDARD;
		break;

	case I2C_SPEED_FAST:
		/* 400 Kbit/s */
		data->bitrate = I2C_BITRATE_FAST;
		break;

	case I2C_SPEED_FAST_PLUS:
		/* 1 Mbit/s */
		data->bitrate = I2C_BITRATE_FAST_PLUS;
		break;

	default:
		/* Not supported */
		return -ERANGE;
	}

	return i2c_npcm_set_baudrate(dev, data->bitrate);
}

/* Prepare the messages of one transaction, from START to STOP */
static int i2c_npcm_combine_msg(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs)
{
	struct i2c_npcm_data *const data = dev->data;
	size_t tx_end = 0;
	uint8_t step = 0;
	uint8_t i;

	for (i = 0U; i < num_msgs; i++) {
		struct i2c_msg *msg = msgs + i;

		if ((msg->flags & I2C_MSG_ADDR_10_BITS) != 0) {
			return -ENOTSUP;
		}

		if ((msg->flags & I2C_MSG_RW_MASK) == I2C_MSG_WRITE) {
			/* support more than one write msg in a transfer */
			if (step != 0) {
				return -EPROTONOSUPPORT;
			}
			if (data->tx_num == 0) {
				data->tx_num = 1;
			} else if ((msg->flags & I2C_MSG_RESTART) != 0) {
				if (msg->len == 0 || data->tx_len[data->tx_num - 1] == 0) {
					/* the DMA cannot send a write without data */
					return -EPROTONOSUPPORT;
				}
				if (data->tx_num == I2C_MAX_TX_WRITES) {
					return -ENOSPC;
				}
				data->tx_num++;
				tx_end = ROUND_UP(tx_end, I2C_DMA_ADDR_ALIGN);
			}
			if (msg->len > sizeof(data->tx_buf) - tx_end) {
				return -ENOSPC;
			}
			memcpy(data->tx_buf + tx_end, msg->buf, msg->len);
			tx_end += msg->len;
			data->tx_len[data->tx_num - 1] += msg->len;
		} else {
			/* just support one read msg in a transfer */
			if (step == 1) {
				return -EPROTONOSUPPORT;
			}
			if (msg->len > sizeof(data->rx_buf)) {
				return -ENOSPC;
			}
			step = 1;
			data->rx_cnt = msg->len;
			data->rx_msg_buf = msg->buf;
		}
	}
	data->tx_cnt = data->tx_len[0];

	return 0;
}

/* Give up the bus and reset the module, without the interrupt handler in between */
static void i2c_npcm_abort_and_reset(const struct device *dev)
{
	unsigned int key = irq_lock();

	i2c_npcm_abort_data(dev);
	i2c_npcm_reset_keep_targets(dev);
	irq_unlock(key);
}

/* The caller holds the mutex */
static int i2c_npcm_free_bus(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	uint8_t i;

	if (i2c_npcm_lines_high(inst)) {
		i2c_npcm_abort_and_reset(dev);
		LOG_DBG("bus recovery skipped, bus is not stuck");
		return 0;
	}

	/* Toggle SCL until the target that holds SDA releases it */
	for (i = 0U; i < I2C_RECOVER_SCL_PULSES; i++) {
		inst->SMBnCST |= BIT(NPCM_SMBnCST_TGSCL);
		k_busy_wait(I2C_RECOVER_BUS_DELAY_US);

		if (NPCM_IS_BIT_SET(inst->SMBnCTL3, NPCM_SMBnCTL3_SDA_LVL)) {
			break;
		}
	}

	i2c_npcm_abort_and_reset(dev);

	if (!i2c_npcm_lines_high(inst)) {
		return -EBUSY;
	}

	return 0;
}

static int i2c_npcm_recover_bus(const struct device *dev)
{
	int ret;

	if (i2c_npcm_mutex_lock(dev, I2C_WAITING_TIME) != 0) {
		return -EBUSY;
	}

	ret = i2c_npcm_free_bus(dev);

	i2c_npcm_mutex_unlock(dev);

	return ret;
}

/*
 * Wait until no other controller owns the bus. Own addresses stay enabled
 * meanwhile, so a transaction addressed to this module is still served.
 */
static int i2c_npcm_wait_bus_free(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(I2C_BUS_FREE_TIMEOUT_MS));
	uint32_t idle_us;

	do {
		if ((inst->SMBnCST & BIT(NPCM_SMBnCST_BB)) == 0) {
			return 0;
		}

		/*
		 * BB is only cleared by a STOP. If both lines stay high longer
		 * than SMBus tHIGH(max) no transaction is in progress, so the
		 * STOP was missed (e.g. the module was enabled mid-transaction).
		 */
		for (idle_us = 0; idle_us < I2C_BUS_IDLE_TIME_US;
		     idle_us += I2C_BUS_IDLE_POLL_US) {
			if (!i2c_npcm_lines_high(inst) ||
			    (inst->SMBnCST & BIT(NPCM_SMBnCST_BB)) == 0) {
				break;
			}
			k_busy_wait(I2C_BUS_IDLE_POLL_US);
		}
		if ((inst->SMBnCST & BIT(NPCM_SMBnCST_BB)) == 0) {
			return 0;
		}
		if (idle_us >= I2C_BUS_IDLE_TIME_US) {
			inst->SMBnCST = BIT(NPCM_SMBnCST_BB);
			return 0;
		}

		k_msleep(1);
	} while (!sys_timepoint_expired(end));

	return -EAGAIN;
}

/*
 * After a lost arbitration the module may not generate another START until
 * it is disabled and enabled again (SMB Bus Error Recovery). Do that once
 * the other controller is done, unless it addresses this module again.
 */
static void i2c_npcm_reset_after_ber(const struct device *dev)
{
	struct i2c_reg *const inst = I2C_INSTANCE(dev);
	struct i2c_npcm_data *const data = dev->data;
	unsigned int key = irq_lock();

	if ((inst->SMBnCST & BIT(NPCM_SMBnCST_BB)) == 0 &&
	    (inst->SMBnST & BIT(NPCM_SMBnST_NMATCH)) == 0 &&
	    data->target_oper_state != I2C_NPCM_OPER_STA_READ &&
	    data->target_oper_state != I2C_NPCM_OPER_STA_WRITE &&
	    data->target_oper_state != I2C_NPCM_OPER_STA_QUICK) {
		i2c_npcm_reset_keep_targets(dev);
	}
	irq_unlock(key);
}

/* Run one transaction, from START to STOP. The caller holds the mutex. */
static int i2c_npcm_transaction(const struct device *dev, struct i2c_msg *msgs,
				uint8_t num_msgs, uint16_t addr)
{
	struct i2c_npcm_data *const data = dev->data;
	int ret;

	ret = i2c_npcm_wait_bus_free(dev);
	if (ret != 0) {
		return ret;
	}

	/*
	 * Own addresses stay enabled: if another controller wins arbitration
	 * and addresses this module, it is served as a target and the
	 * transfer is retried, instead of NACKing that controller.
	 */
	data->rx_cnt = 0;
	data->tx_cnt = 0;
	data->tx_off = 0;
	data->tx_num = 0;
	data->tx_idx = 0;
	memset(data->tx_len, 0, sizeof(data->tx_len));
	data->dev_addr = addr << 1;
	data->ctrl_oper_state = I2C_NPCM_OPER_STA_START;
	data->err_code = 0;
	data->lost_bus = false;
	ret = i2c_npcm_combine_msg(dev, msgs, num_msgs);
	if (ret != 0) {
		data->ctrl_oper_state = I2C_NPCM_OPER_STA_IDLE;
		return ret;
	}

	if (data->rx_cnt == 0 && data->tx_cnt == 0) {
		/* Quick command */
		if (num_msgs != 1) {
			/* Quick command must have one msg */
			data->ctrl_oper_state = I2C_NPCM_OPER_STA_IDLE;
			return -EPROTONOSUPPORT;
		}
		if ((msgs->flags & I2C_MSG_RW_MASK) == I2C_MSG_WRITE) {
			data->dev_addr = data->dev_addr & 0xFE;
		} else {
			data->dev_addr = data->dev_addr | 0x1;
		}
	}

	k_sem_reset(&data->sync_sem);

	i2c_npcm_start(dev);

	ret = i2c_npcm_wait_completion(dev);

	if (ret == 0 && data->rx_cnt != 0) {
		sys_cache_data_invd_range(data->rx_buf, data->rx_cnt);
		memcpy(data->rx_msg_buf, data->rx_buf, data->rx_cnt);
	}

	if (data->err_code == -EAGAIN) {
		/*
		 * Another controller owns the bus now. Let it finish; only
		 * clock the bus free if it never does. The message was not
		 * sent either way, so the caller has to retry it.
		 */
		if (!data->lost_bus || i2c_npcm_wait_bus_free(dev) != 0) {
			(void)i2c_npcm_free_bus(dev);
		} else {
			i2c_npcm_reset_after_ber(dev);
		}
		ret = -EAGAIN;
	}

	return ret;
}

static int i2c_npcm_transfer(const struct device *dev, struct i2c_msg *msgs, uint8_t num_msgs,
			     uint16_t addr)
{
	uint8_t first = 0;
	uint8_t i;
	int ret = 0;

	if (i2c_npcm_mutex_lock(dev, I2C_WAITING_TIME) != 0) {
		return -EBUSY;
	}

	/* A STOP ends a transaction, the messages after it start a new one */
	for (i = 0; i < num_msgs && ret == 0; i++) {
		if ((msgs[i].flags & I2C_MSG_STOP) != 0 || i == num_msgs - 1) {
			ret = i2c_npcm_transaction(dev, &msgs[first], i - first + 1, addr);
			first = i + 1;
		}
	}

	i2c_npcm_mutex_unlock(dev);

	return ret;
}

static DEVICE_API(i2c, i2c_npcm_driver_api) = {
	.configure = i2c_npcm_configure,
	.transfer = i2c_npcm_transfer,
	.target_register = i2c_npcm_target_register,
	.target_unregister = i2c_npcm_target_unregister,
	.recover_bus = i2c_npcm_recover_bus,
#ifdef CONFIG_I2C_RTIO
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
};

#define I2C_NPCM_INIT(inst)                                                                        \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
                                                                                                   \
	static int i2c_npcm_init_##inst(const struct device *dev)                                  \
	{                                                                                          \
		int ret;                                                                           \
                                                                                                   \
		ret = i2c_npcm_init(dev);                                                          \
		if (ret != 0) {                                                                    \
			return ret;                                                                \
		}                                                                                  \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), i2c_npcm_isr,         \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQN(inst));                                                    \
                                                                                                   \
		return 0;                                                                          \
	}                                                                                          \
                                                                                                   \
	static const struct i2c_npcm_config i2c_npcm_cfg_##inst = {                                \
		.base = DT_INST_REG_ADDR(inst),                                                    \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                               \
		.clk_id = DT_INST_PHA(inst, clocks, clk_id),                                       \
		.default_bitrate = DT_INST_PROP(inst, clock_frequency),                            \
		.transfer_timeout = I2C_DT_INST_TRANSFER_TIMEOUT(inst),                            \
		.scl_low_timeout_ms = DT_INST_PROP_OR(inst, scl_low_timeout_ms, 0),                \
		.transaction_timeout_ms = DT_INST_PROP_OR(inst, transaction_timeout_ms, 0),        \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
	};                                                                                         \
                                                                                                   \
	static struct i2c_npcm_data i2c_npcm_data_##inst;                                          \
                                                                                                   \
	I2C_DEVICE_DT_INST_DEFINE(inst, i2c_npcm_init_##inst, NULL, &i2c_npcm_data_##inst,         \
				  &i2c_npcm_cfg_##inst, PRE_KERNEL_1, CONFIG_I2C_INIT_PRIORITY,    \
				  &i2c_npcm_driver_api);

DT_INST_FOREACH_STATUS_OKAY(I2C_NPCM_INIT)
