/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_REGS_H_
#define ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_REGS_H_

#include <zephyr/sys/util.h>

/* Crystal oscillator frequency */
#define SX127X_XTAL_HZ 32000000ULL

/* Registers shared by both modems */
#define SX127X_REG_FIFO        0x00U
#define SX127X_REG_OPMODE      0x01U
#define SX127X_REG_FRF_MSB     0x06U
#define SX127X_REG_PA_CONFIG   0x09U
#define SX127X_REG_PA_RAMP     0x0AU
#define SX127X_REG_OCP         0x0BU
#define SX127X_REG_LNA         0x0CU
#define SX127X_REG_DIO_MAPPING 0x40U
#define SX127X_REG_VERSION     0x42U
#define SX127X_REG_PA_DAC      0x4DU

/* FSK modem registers */
#define SX127X_REG_BITRATE_MSB     0x02U
#define SX127X_REG_FDEV_MSB        0x04U
#define SX127X_REG_RX_CONFIG       0x0DU
#define SX127X_REG_RSSI_VALUE      0x11U
#define SX127X_REG_RX_BW           0x12U
#define SX127X_REG_AFC_BW          0x13U
#define SX127X_REG_PREAMBLE_DETECT 0x1FU
#define SX127X_REG_PREAMBLE_MSB    0x25U
#define SX127X_REG_SYNC_CONFIG     0x27U
#define SX127X_REG_SYNC_VALUE_1    0x28U
#define SX127X_REG_PACKET_CONFIG_1 0x30U
#define SX127X_REG_PACKET_CONFIG_2 0x31U
#define SX127X_REG_PAYLOAD_LENGTH  0x32U
#define SX127X_REG_FIFO_THRESH     0x35U
#define SX127X_REG_IMAGE_CAL       0x3BU
#define SX127X_REG_IRQ_FLAGS_1     0x3EU
#define SX127X_REG_IRQ_FLAGS_2     0x3FU
#define SX127X_REG_BITRATE_FRAC    0x5DU

/* LoRa modem registers */
#define SX127X_REG_LR_FIFO_ADDR_PTR       0x0DU
#define SX127X_REG_LR_FIFO_TX_BASE_ADDR   0x0EU
#define SX127X_REG_LR_FIFO_RX_BASE_ADDR   0x0FU
#define SX127X_REG_LR_FIFO_RX_CURRENT     0x10U
#define SX127X_REG_LR_IRQ_FLAGS_MASK      0x11U
#define SX127X_REG_LR_IRQ_FLAGS           0x12U
#define SX127X_REG_LR_RX_NB_BYTES         0x13U
#define SX127X_REG_LR_PKT_SNR_VALUE       0x19U
#define SX127X_REG_LR_PKT_RSSI_VALUE      0x1AU
#define SX127X_REG_LR_RSSI_VALUE          0x1BU
#define SX127X_REG_LR_MODEM_CONFIG_1      0x1DU
#define SX127X_REG_LR_MODEM_CONFIG_2      0x1EU
#define SX127X_REG_LR_SYMB_TIMEOUT_LSB    0x1FU
#define SX127X_REG_LR_PREAMBLE_MSB        0x20U
#define SX127X_REG_LR_PREAMBLE_LSB        0x21U
#define SX127X_REG_LR_PAYLOAD_LENGTH      0x22U
#define SX127X_REG_LR_MAX_PAYLOAD_LENGTH  0x23U
#define SX127X_REG_LR_MODEM_CONFIG_3      0x26U
#define SX127X_REG_LR_DETECT_OPTIMIZE     0x31U
#define SX127X_REG_LR_INVERT_IQ           0x33U
#define SX127X_REG_LR_HIGH_BW_OPTIMIZE_1  0x36U
#define SX127X_REG_LR_DETECTION_THRESHOLD 0x37U
#define SX127X_REG_LR_SYNC_WORD           0x39U
#define SX127X_REG_LR_HIGH_BW_OPTIMIZE_2  0x3AU
#define SX127X_REG_LR_INVERT_IQ_2         0x3BU

/* RegOpMode */
#define SX127X_OPMODE_LONG_RANGE BIT(7)
/* Access to the low frequency test registers, as out of reset */
#define SX127X_OPMODE_LF_ON      BIT(3)
#define SX127X_OPMODE_SLEEP      0x00U
#define SX127X_OPMODE_STANDBY    0x01U
#define SX127X_OPMODE_TX         0x03U
#define SX127X_OPMODE_RX         0x05U

/* RegPaConfig, RegPaDac, RegOcp */
#define SX127X_PA_CONFIG_PA_BOOST     BIT(7)
#define SX127X_PA_CONFIG_MAX_POWER(x) ((uint8_t)((x) << 4))
#define SX127X_PA_DAC_MASK            GENMASK(2, 0)
#define SX127X_PA_DAC_DEFAULT         0x04U
#define SX127X_PA_DAC_20_DBM          0x07U
#define SX127X_OCP_100_MA             0x2BU
#define SX127X_OCP_240_MA             0x3BU

/* RegPaRamp */
#define SX127X_PA_RAMP_SHAPING_MASK  GENMASK(6, 5)
#define SX127X_PA_RAMP_SHAPING_NONE  0x00U
#define SX127X_PA_RAMP_SHAPING_BT_1  0x20U
#define SX127X_PA_RAMP_SHAPING_BT_05 0x40U
#define SX127X_PA_RAMP_SHAPING_BT_03 0x60U
#define SX127X_PA_RAMP_40_US         0x09U

/* RegLna */
#define SX127X_LNA_GAIN_G1  0x20U
#define SX127X_LNA_BOOST_HF 0x03U

/* RegDioMapping1 */
#define SX127X_DIO_MAPPING_FSK   0x00U
#define SX127X_DIO_MAPPING_LR_RX 0x00U
#define SX127X_DIO_MAPPING_LR_TX 0x40U

/* RegRxConfig: AGC on, receiver triggered by the preamble detector */
#define SX127X_RX_CONFIG_AGC_PREAMBLE 0x0EU
#define SX127X_RX_CONFIG_AGC          0x08U

/* RegPreambleDetect: detector on, tolerance of 10 chip errors */
#define SX127X_PREAMBLE_DETECT_ON      BIT(7)
#define SX127X_PREAMBLE_DETECT_SIZE(n) ((uint8_t)(((n) - 1U) << 5))
#define SX127X_PREAMBLE_DETECT_TOL     0x0AU
#define SX127X_PREAMBLE_DETECT_TOL_MAX 0x1FU

/* RegSyncConfig */
#define SX127X_SYNC_CONFIG_ON      BIT(4)
#define SX127X_SYNC_CONFIG_SIZE(n) ((uint8_t)((n) - 1U))

/* RegPacketConfig1 */
#define SX127X_PACKET_CONFIG_1_VARIABLE  BIT(7)
#define SX127X_PACKET_CONFIG_1_WHITENING 0x40U
#define SX127X_PACKET_CONFIG_1_CRC_ON    BIT(4)
#define SX127X_PACKET_CONFIG_1_CRC_KEEP  BIT(3)

/* RegPacketConfig2 */
#define SX127X_PACKET_CONFIG_2_PACKET_MODE BIT(6)
#define SX127X_PACKET_CONFIG_2_LEN_MSB     GENMASK(2, 0)

/* RegFifoThresh */
#define SX127X_FIFO_THRESH_TX_NOT_EMPTY BIT(7)

/* RegImageCal: no automatic calibration, ImageCalStart */
#define SX127X_IMAGE_CAL_START   0x42U
#define SX127X_IMAGE_CAL_RUNNING BIT(5)

/* RegIrqFlags2 */
#define SX127X_IRQ2_FIFO_EMPTY    BIT(6)
#define SX127X_IRQ2_FIFO_LEVEL    BIT(5)
#define SX127X_IRQ2_FIFO_OVERRUN  BIT(4)
#define SX127X_IRQ2_PACKET_SENT   BIT(3)
#define SX127X_IRQ2_PAYLOAD_READY BIT(2)
#define SX127X_IRQ2_CRC_OK        BIT(1)

/* LoRa RegIrqFlags */
#define SX127X_LR_IRQ_RX_TIMEOUT BIT(7)
#define SX127X_LR_IRQ_RX_DONE    BIT(6)
#define SX127X_LR_IRQ_CRC_ERROR  BIT(5)
#define SX127X_LR_IRQ_TX_DONE    BIT(3)
#define SX127X_LR_IRQ_ALL        0xFFU

/* LoRa RegModemConfig1, 2 and 3 */
#define SX127X_LR_MODEM_CONFIG_1(bw, cr, implicit)                                                 \
	((uint8_t)(((bw) << 4) | ((cr) << 1) | ((implicit) ? 1U : 0U)))
#define SX127X_LR_MODEM_CONFIG_2(sf, crc) ((uint8_t)(((sf) << 4) | ((crc) ? BIT(2) : 0U)))
#define SX127X_LR_MODEM_CONFIG_3_LDRO     BIT(3)
#define SX127X_LR_MODEM_CONFIG_3_AGC_AUTO BIT(2)

/* LoRa SF6 needs its own detection settings */
#define SX127X_LR_DETECT_OPTIMIZE_MASK GENMASK(2, 0)
#define SX127X_LR_DETECT_OPTIMIZE_SF6  0x05U
#define SX127X_LR_DETECT_OPTIMIZE_SF7  0x03U
#define SX127X_LR_DETECTION_THR_SF6    0x0CU
#define SX127X_LR_DETECTION_THR_SF7    0x0AU

/* LoRa receiver IF, SX1276/77/78/79 errata 2.3 */
#define SX127X_REG_LR_IF_FREQ_1           0x2FU
#define SX127X_REG_LR_IF_FREQ_2           0x30U
#define SX127X_LR_DETECT_OPTIMIZE_AUTO_IF BIT(7)
#define SX127X_LR_IF_FREQ_1_BW_7          0x48U
#define SX127X_LR_IF_FREQ_1_BW_NARROW     0x44U
#define SX127X_LR_IF_FREQ_1_BW_WIDE       0x40U

/* LoRa IQ polarity */
#define SX127X_LR_INVERT_IQ_MASK   0xBEU
#define SX127X_LR_INVERT_IQ_RX     BIT(6)
#define SX127X_LR_INVERT_IQ_TX_OFF BIT(0)
#define SX127X_LR_INVERT_IQ_2_ON   0x19U
#define SX127X_LR_INVERT_IQ_2_OFF  0x1DU

/* LoRa sensitivity optimization at 500 kHz, SX1276/77/78/79 errata 2.1 */
#define SX127X_LR_HIGH_BW_OPT_1_500   0x02U
#define SX127X_LR_HIGH_BW_OPT_1_OTHER 0x03U
#define SX127X_LR_HIGH_BW_OPT_2_HF    0x64U
#define SX127X_LR_HIGH_BW_OPT_2_LF    0x7FU

#define SX127X_LR_SYNC_WORD_PUBLIC  0x34U
#define SX127X_LR_SYNC_WORD_PRIVATE 0x12U

#define SX127X_VERSION_SX1276 0x12U

#endif /* ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_REGS_H_ */
