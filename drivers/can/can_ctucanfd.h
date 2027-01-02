/*
 * Copyright (c) 2026 Paul Wedeck
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_CAN_CTUCANFD_H_
#define ZEPHYR_DRIVERS_CAN_CTUCANFD_H_

#include <zephyr/drivers/can.h>

#define CTUCAN_REG_DEVICE_ID_VERSION 0x0
#define CTUCAN_REG_MODE_SETTINGS     0x4
#define CTUCAN_REG_STATUS            0x8
#define CTUCAN_REG_COMMAND           0xc

#define CTUCAN_REG_INT_STAT     0x10
#define CTUCAN_REG_INT_ENA_SET  0x14
#define CTUCAN_REG_INT_ENA_CLR  0x18
#define CTUCAN_REG_INT_MASK_SET 0x1c
#define CTUCAN_REG_INT_MASK_CLR 0x20

#define CTUCAN_REG_BTR    0x24
#define CTUCAN_REG_BTR_FD 0x28

#define CTUCAN_REG_EWL_ERP_FAULT_STATE 0x2c
#define CTUCAN_REG_REC_TEC             0x30
#define CTUCAN_REG_ERR_NORM_FD         0x34
#define CTUCAN_REG_CTR_PRES            0x38

#define CTUCAN_REG_FILTER_A_MASK   0x3c
#define CTUCAN_REG_FILTER_A_VAL    0x40
#define CTUCAN_REG_FILTER_B_MASK   0x44
#define CTUCAN_REG_FILTER_B_VAL    0x48
#define CTUCAN_REG_FILTER_C_MASK   0x4c
#define CTUCAN_REG_FILTER_C_VAL    0x50
#define CTUCAN_REG_FILTER_RAN_LOW  0x54
#define CTUCAN_REG_FILTER_RAN_HIGH 0x58

#define CTUCAN_REG_FILTER_CONTROL_STATUS 0x5c

#define CTUCAN_REG_RX_MEM_INFO 0x60
#define CTUCAN_REG_RX_POINTERS 0x64

#define CTUCAN_REG_RX_STATUS_SETTINGS 0x68
#define CTUCAN_REG_RX_DATA            0x6c

#define CTUCAN_REG_TX_STATUS            0x70
#define CTUCAN_REG_TX_COMMAND_TXTB_INFO 0x74
#define CTUCAN_REG_TX_PRIORITY          0x78

#define CTUCAN_REG_ERR_CAPT_RETR_CTR_ALC_TS_INFO 0x7c

#define CTUCAN_REG_TRV_DELAY_SSP_CFG 0x80

#define CTUCAN_REG_RX_FR_CTR 0x84
#define CTUCAN_REG_TX_FR_CTR 0x88

#define CTUCAN_REG_DEBUG_REGISTER 0x8c
#define CTUCAN_REG_YOLO_REG       0x90

#define CTUCAN_REG_TIMESTAMP_LOW  0x94
#define CTUCAN_REG_TIMESTAMP_HIGH 0x98

#define CTUCAN_DEVICE_ID_MASK  0xffff
#define CTUCAN_DEVICE_ID       0xcafd
#define CTUCAN_MODE_RST        BIT(0)
#define CTUCAN_MODE_BMM        BIT(1)
#define CTUCAN_MODE_STM        BIT(2)
#define CTUCAN_MODE_FDE        BIT(4)
#define CTUCAN_MODE_ERFM       BIT(12)
#define CTUCAN_MODE_LOWER_INIT 0x10

#define CTUCAN_SETTINGS_ILBP BIT(16 + 5)
#define CTUCAN_SETTINGS_ENA  BIT(16 + 6)

#define CTUCAN_TEC_MASK GENMASK(8, 0)
#define CTUCAN_REC_MASK GENMASK(24, 16)

#define CTUCAN_FAULT_STATE_ERA BIT(16)
#define CTUCAN_FAULT_STATE_ERP BIT(17)
#define CTUCAN_FAULT_STATE_BOF BIT(18)

#define CTUCAN_INT_RXI    BIT(0)
#define CTUCAN_INT_TXI    BIT(1)
#define CTUCAN_INT_EWLI   BIT(2)
#define CTUCAN_INT_FCSI   BIT(4)
#define CTUCAN_INT_TXBHCI BIT(11)

#define CTUCAN_MIN_TXT 2
#define CTUCAN_MAX_TXT 8

#define CTUCAN_RX_STATUS_RXE   BIT(0)
#define CTUCAN_RX_STATUS_RXMOF BIT(2)

#define CTUCAN_TXS_MASK          0xf
#define CTUCAN_TXS_MASK_IDX(idx) (CTUCAN_TXS_MASK << ((idx) * 4))
#define CTUCAN_TXS_NOT_EXIST     0
#define CTUCAN_TXS_RDY           1
#define CTUCAN_TXS_TRAN          2
#define CTUCAN_TXS_ABTP          3
#define CTUCAN_TXS_TOK           4
#define CTUCAN_TXS_ERR           6
#define CTUCAN_TXS_ABT           7
#define CTUCAN_TXS_ETY           8
#define CTUCAN_TXS_PER           9

#define CTUCAN_TX_COMMAND_TXT_OFF 8
#define CTUCAN_TX_COMMAND_TXCE    BIT(0)
#define CTUCAN_TX_COMMAND_TXCR    BIT(1)

#define CTUCAN_TXT_SIZE 0x100

#define CTUCAN_FRAME_FORMAT_W     0x0
#define CTUCAN_FRAME_IDENTIFIER_W 0x4
#define CTUCAN_FRAME_DATA_W       0x10

#define CTUCAN_FRAME_FORMAT_DLC     0xf
#define CTUCAN_FRAME_FORMAT_ERF     BIT(4)
#define CTUCAN_FRAME_FORMAT_RTR     BIT(5)
#define CTUCAN_FRAME_FORMAT_IDE     BIT(6)
#define CTUCAN_FRAME_FORMAT_FDF     BIT(7)
#define CTUCAN_FRAME_FORMAT_BRS     BIT(9)
#define CTUCAN_FRAME_FORMAT_ESI_RSV BIT(10)

#define CTUCAN_FRAME_IDENTIFIER_BASE (BIT_MASK(11) << 18)
#define CTUCAN_FRAME_IDENTIFIER_EXT  BIT_MASK(29)

static const struct can_timing CTUCAN_TIMING_MIN = {
	.sjw = 0,
	.prop_seg = 0,
	.phase_seg1 = 0,
	.phase_seg2 = 0,
	.prescaler = 1,
};

static const struct can_timing CTUCAN_TIMING_MAX = {
	.sjw = 31,
	.prop_seg = 127,
	.phase_seg1 = 63,
	.phase_seg2 = 63,
	.prescaler = 255,
};

static const struct can_timing CTUCAN_TIMING_DATA_MIN = {
	.sjw = 0,
	.prop_seg = 0,
	.phase_seg1 = 0,
	.phase_seg2 = 0,
	.prescaler = 1,
};

static const struct can_timing CTUCAN_TIMING_DATA_MAX = {
	.sjw = 31,
	.prop_seg = 255,
	.phase_seg1 = 31,
	.phase_seg2 = 31,
	.prescaler = 255,
};

#endif /*ZEPHYR_DRIVERS_CAN_CTUCANFD_H_*/
