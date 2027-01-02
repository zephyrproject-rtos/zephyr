/*
 * Copyright (c) 2026 Realtek Semiconductor, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_USB_UDC_RTS5817_H
#define ZEPHYR_DRIVERS_USB_UDC_RTS5817_H

#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>

/* Dlink registers */
/* Value of PG_POW1_ON_T in R_AL_PG_CNT0, the mask is in dlink_sys_reg.h */
#define PG_POW1_ON_T_VAL 0x1dU

#define R_USB2_ANA_CFG0 0x00UL
#define REG_ADJR_MASK   GENMASK(27, 24)
#define REG_ADJR_VAL    0x08U
#define REG_AUTO_K      BIT(16)
#define REG_AUTO_K_VAL  0U

#define R_USB2_ANA_CFG6 0x18UL
#define REG_SH_0_MASK   GENMASK(11, 8)
#define REG_SH_0_VAL    0x0AU

#define R_USB2_ANA_CFG7 0x1CUL
#define REG_SRC_0_MASK  GENMASK(28, 26)
#define REG_SRC_0_VAL   0x05U

#define R_USB2_CTL_CFG0 0x20UL
#define R_USB2_CTL_CFG1 0x24UL
#define EXT_CTRL        BIT(19)

#define R_USB2_CTL_CFG2   0x28UL
#define REG_SEN_NORM_MASK GENMASK(3, 0)
#define REG_SEN_NORM_VAL  0x09U

#define R_USB2_PHY_CFG0    0x2CUL
#define R_USB2_PHY_CFG1    0x30UL
#define R_USB2_PHY_CFG2    0x34UL
#define FORCE_FREQ_TOP_RST BIT(29)
#define R_USB2_PHY_STATUS  0x38UL

/* SIE EP0 registers */
#define R_U2SIE_EP0_IRQ_EN            0x00UL
#define R_U2SIE_EP0_IRQ_STATUS        0x08UL
#define USB_EP0_CTRL_STATUS_INT       BIT(7)
#define USB_EP0_SETUP_PACKET_INT      BIT(6)
#define USB_EP0_CTRL_STATUS_END_INT   BIT(5)
#define USB_EP0_OUT_SHORTPKT_RECV_INT BIT(4)
#define USB_EP0_DATAPKT_RECV_INT      BIT(3)
#define USB_EP0_DATAPKT_TRANS_INT     BIT(2)
#define USB_EP0_OUTTOKEN_INT          BIT(1)
#define USB_EP0_INTOKEN_INT           BIT(0)
#define USB_EP0_INT_MASK              GENMASK(7, 0)

#define R_U2SIE_EP0_CFG 0x0CUL
#define EP0_NAKOUT_MODE BIT(0)

#define R_U2SIE_EP0_CTL0 0x10UL
#define EP0_RESET        BIT(2)
#define EP0_STALL        BIT(1)

#define R_U2SIE_EP0_CTL1 0x14UL
#define EP0_CSH          BIT(0)

#define R_U2SIE_EP0_MAXPKT 0x18UL
#define EP0_MAXPKT_MASK    GENMASK(6, 0)

#define R_U2SIE_EP0_SETUP_DATA0 0x1CUL
#define R_U2SIE_EP0_SETUP_DATA1 0x20UL

/* MC EP0 registers */
#define R_U2MC_EP0_CTL   0x0000UL
#define U_BUF0_EP0_RX_EN BIT(16)
#define U_BUF0_EP0_TX_EN BIT(0)

#define R_U2MC_EP0_BC       0x0004UL
#define U2MC_EP0_TX_BC_MASK GENMASK(15, 0)
#define U2MC_EP0_RX_BC_MASK GENMASK(31, 16)
#define R_U2MC_EP0_DUMMY    0x0008UL
#define R_U2MC_EP0_BUF_BASE 0x0400UL
#define R_U2MC_EP0_BUF_TOP  0x043FUL

/* SIE SYS registers */
#define R_U2SIE_SYS_CTRL            0x00UL
#define CFG_FORCE_FW_REMOTE_WAKEUP  BIT(6)
#define MODE_HS                     BIT(4)
#define CFG_FORCE_FS_JMP_SPD_NEG_FS BIT(3)
#define SUSPEND_EN                  BIT(2)
#define CONNECT_EN                  BIT(0)

#define R_U2SIE_SYS_ADDR        0x04UL
#define U2SIE_SYS_ADDR_SET_MASK GENMASK(6, 0)
#define U2SIE_SYS_ADDR_FORCE    BIT(7)
#define DEVADDR_MAX             127U

#define R_U2SIE_SYS_IRQ_EN      0x08UL
#define R_U2SIE_SYS_IRQ_STATUS  0x10UL
#define USB_LS_SOF_INTERVAL_INT BIT(7)
#define USB_LS_L1_RESUME_INT    BIT(6)
#define USB_LS_L1_SLEEP_INT     BIT(5)
#define USB_LS_PORT_RST_INT     BIT(4)
#define USB_LS_RESUME_INT       BIT(3)
#define USB_LS_SUSPEND_INT      BIT(2)
#define USB_LS_SOF_INT          BIT(1)
#define USB_LS_LINE_STATE_INT   BIT(0)
#define USB_LS_INT_MASK         GENMASK(7, 0)

#define R_U2SIE_SYS_FORCE_CMD 0x14UL

#define R_U2SIE_SYS_UTMI_CTRL 0x18UL
#define FORCE_FS              BIT(6)

/* Endpoint registers */
#define U2SIE_EP_REG_INTERVAL 0x100UL

#define U2SIE_EP0_REG_OFFSET 0x000UL
#define U2SIE_EPG_REG_OFFSET 0x700UL

#define U2MC_EP0_REG_OFFSET 0x0000UL
#define U2MC_EPA_REG_OFFSET 0x0800UL
#define U2MC_EPB_REG_OFFSET 0x1000UL
#define U2MC_EPC_REG_OFFSET 0x1800UL
#define U2MC_EPD_REG_OFFSET 0x1C00UL
#define U2MC_EPE_REG_OFFSET 0x2000UL
#define U2MC_EPF_REG_OFFSET 0x2800UL

#define R_EP_U2SIE_CTL       0x00UL
#define EP_MAXPKT_MASK       GENMASK(25, 16)
#define EP_EPNUM_MASK        GENMASK(11, 8)
#define EP_NAKOUT_MODE       BIT(4)
#define EP_FORCE_TOGGLE      BIT(3)
#define USB_EP_DATA_ID_DATA0 0U
#define USB_EP_DATA_ID_DATA1 1U
#define EP_RESET             BIT(2)
#define EP_STALL             BIT(1)
#define EP_EN                BIT(0)

#define R_EP_U2SIE_IRQ_EN             0x04UL
#define R_EP_U2SIE_IRQ_STATUS         0x0CUL
/* The interrupt enables that the driver uses fit in the low 4 bits of an endpoint register */
#define EP_IRQ_EN_FIELD_WIDTH         4U
#define EP_IRQ_EN_FIELD_MASK          GENMASK(3, 0)
#define USB_EP_INT_ALL                GENMASK(7, 0)
/* Note: some regs of EPG are different */
#define R_EPG_U2SIE_IRQ_STATUS        0x08UL
#define USB_EP_TOKEN_INT              BIT(0)
#define USB_BULKOUT_DATAPKT_RECV_INT  BIT(1)
#define USB_BULKOUT_SHORTPKT_RECV_INT BIT(2)
#define USB_BULKIN_TRANS_END_INT      BIT(1)
#define USB_INTOUT_DATAPKT_RECV_INT   BIT(1)
#define USB_INTIN_DATAPKT_TRANS_INT   BIT(1)
#define USB_EPA_INT_MASK                                                                           \
	(USB_EP_TOKEN_INT | USB_BULKOUT_DATAPKT_RECV_INT | USB_BULKOUT_SHORTPKT_RECV_INT)
#define USB_EPB_INT_MASK (USB_EP_TOKEN_INT | USB_BULKIN_TRANS_END_INT)
#define USB_EPC_INT_MASK (USB_EP_TOKEN_INT | USB_INTIN_DATAPKT_TRANS_INT)
#define USB_EPD_INT_MASK (USB_EP_TOKEN_INT | USB_INTIN_DATAPKT_TRANS_INT)
#define USB_EPE_INT_MASK USB_EPA_INT_MASK
#define USB_EPF_INT_MASK USB_EPB_INT_MASK
#define USB_EPG_INT_MASK (USB_EP_TOKEN_INT | USB_INTOUT_DATAPKT_RECV_INT)

#define R_EPG_U2SIE_INTOUT_MC 0x0CUL
#define EPG_EP_OUT_DATA_DONE  BIT(0)

#define R_EPG_U2SIE_INTOUT_BUF0 0x10UL
#define R_EPG_U2SIE_INTOUT_LEN  0x90UL
#define EPG_INTOUT_LEN_MASK     GENMASK(7, 0)

#define R_EP_U2MC_BULK_IRQ  0x00UL
#define R_EP_U2MC_BULK_EN   0x04UL
#define EP_MC_INT_DMA_DONE  BIT(0)
#define EP_MC_INT_SIE_DONE  BIT(5)
#define USB_EPA_MC_INT_MASK EP_MC_INT_DMA_DONE
#define USB_EPB_MC_INT_MASK (EP_MC_INT_DMA_DONE | EP_MC_INT_SIE_DONE)
#define USB_EPE_MC_INT_MASK EP_MC_INT_DMA_DONE
#define USB_EPF_MC_INT_MASK (EP_MC_INT_DMA_DONE | EP_MC_INT_SIE_DONE)

#define R_EP_U2MC_BULK_FIFO_CTL 0x08UL
#define EP_CFG_AUTO_FIFO_VALID  BIT(8)
#define EP_FIFO_VALID           BIT(1)
#define EP_FIFO_FLUSH           BIT(0)

/* USB endpoint FIFO depth, only EPA/EPB/EPE/EPF have FIFO */
#define R_EP_U2MC_BULK_FIFO_BC 0x0CUL
#define USB_EPA_FIFO_DEPTH     1024U
#define USB_EPB_FIFO_DEPTH     1024U
#define USB_EPE_FIFO_DEPTH     1024U
#define USB_EPF_FIFO_DEPTH     1024U

#define R_EP_U2MC_BULK_FIFO_MODE 0x14UL
#define EP_FIFO_EN               BIT(0)

#define R_EP_U2MC_BULK_DMA_CTRL 0x20UL
#define EP_U_PE_TRANS_DIR       BIT(1)
#define EP_DMA_DIR_BULK_OUT     0U
#define EP_DMA_DIR_BULK_IN      1U
#define EP_U_PE_TRANS_EN        BIT(0)

#define R_EP_U2MC_BULK_DMA_LENGTH 0x24UL
#define EP_U_PE_TRANS_LEN_MASK    GENMASK(15, 0)

#define R_EP_U2MC_BULK_DMA_ADDR 0x28UL

#define R_EP_U2MC_INTIN_CTL 0x00UL
#define EP_U_INT_BUF_EN     BIT(0)

#define R_EP_U2MC_INTIN_BC      0x04UL
#define EP_U_INT_BUF_TX_BC_MASK GENMASK(7, 0)

#define R_EP_U2MC_INTIN_BUF0 0x08UL

/* USB endpoint logic number config */
#define USB_EPA_DIR USB_EP_DIR_OUT
#define USB_EPB_DIR USB_EP_DIR_IN
#define USB_EPC_DIR USB_EP_DIR_IN
#define USB_EPD_DIR USB_EP_DIR_IN
#define USB_EPE_DIR USB_EP_DIR_OUT
#define USB_EPF_DIR USB_EP_DIR_IN
#define USB_EPG_DIR USB_EP_DIR_OUT

/* Define endpoint maximum packet size */
#define USB_EP0_MPS        0x40UL
#define USB_BULK_MPS_HS    0x0200UL
#define USB_BULK_MPS_FS    0x0040UL
#define USB_INT_EPG_MPS_HS 0x80UL
#define USB_INT_EPG_MPS_FS 0x40UL
#define USB_INT_EPC_MPS_HS 0x80UL
#define USB_INT_EPC_MPS_FS 0x40UL
#define USB_INT_EPD_MPS    0x40UL

#endif /* ZEPHYR_DRIVERS_USB_UDC_RTS5817_H */
