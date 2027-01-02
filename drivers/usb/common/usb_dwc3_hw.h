/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_USB_COMMON_USB_DWC3_HW
#define ZEPHYR_DRIVERS_USB_COMMON_USB_DWC3_HW

#include <stddef.h>
#include <stdint.h>
#include <zephyr/toolchain.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Byte offsets from the controller base. Only event buffer 0 and PHY 0 are used. */
enum dwc3_register {
	DWC3_GSNPSID = 0xc120,
	DWC3_VER_NUMBER = 0xc1a0,
	DWC3_VER_TYPE = 0xc1a4,
	DWC3_GHWPARAMS0 = 0xc140,
	DWC3_GHWPARAMS8 = 0xc600,
	DWC3_GHWPARAMS9 = 0xc6e0,

	DWC3_GCTL = 0xc110,
	DWC3_GUCTL = 0xc12c,
	DWC3_GUCTL1 = 0xc11c,
	DWC3_GUCTL2 = 0xc19c,
	DWC3_GFLADJ = 0xc630,
	DWC3_GUSB2PHYCFG = 0xc200,
	DWC3_GUSB3PIPECTL = 0xc2c0,

	DWC3_GSBUSCFG0 = 0xc100,
	DWC3_GRXTHRCFG = 0xc10c,
	DWC3_GTXTHRCFG = 0xc108,
	DWC3_GRXFIFOSIZ = 0xc380,
	DWC3_GTXFIFOSIZ0 = 0xc300,

	DWC3_GEVNTADRLO = 0xc400,
	DWC3_GEVNTADRHI = 0xc404,
	DWC3_GEVNTSIZ = 0xc408,
	DWC3_GEVNTCOUNT = 0xc40c,
	DWC3_DEV_IMOD = 0xca00,

	DWC3_DCFG = 0xc700,
	DWC3_DCFG1 = 0xc740,
	DWC3_DCTL = 0xc704,
	DWC3_DSTS = 0xc70c,
	DWC3_DEVTEN = 0xc708,
	DWC3_DALEPENA = 0xc720,
};

#define DWC3_GTXFIFOSIZ(idx) (DWC3_GTXFIFOSIZ0 + 4U * (idx))

/* Hardware identity and synthesis options. */
enum dwc3_family {
	DWC3_IP = 0x5533,
	DWC31_IP = 0x3331,
	DWC32_IP = 0x3332,
	DWC4_IP = 0x3430,
};

/* GSNPSID has a 16-bit release code. DWC_usb31 reports ASCII digits in VER_NUMBER. */
#define DWC3_RELEASE(code) (((uint32_t)DWC3_IP << 16) | (code))
#define DWC31_RELEASE_120A 0x3132302aU
#define DWC31_RELEASE_180A 0x3138302aU
#define DWC31_RELEASE_190A 0x3139302aU
#define DWC31_RELEASE_200A 0x3230302aU

#define DWC3_ID_FAMILY          GENMASK(31, 16)
#define DWC3_HW_ROLE            GENMASK(1, 0)
#define DWC3_HW_DEVICE          0U
#define DWC3_HW_HOST            1U
#define DWC3_HW_DUAL            2U
#define DWC3_HW_BUS_WIDTH       GENMASK(15, 8)
#define DWC3_HW_POWER           GENMASK(25, 24)
#define DWC3_POWER_NONE         0U
#define DWC3_POWER_CLOCK        1U
#define DWC3_POWER_HIBERNATE    2U
#define DWC3_HW_SS              GENMASK(1, 0)
#define DWC3_SS_NONE            0U
#define DWC3_SS_GEN1            1U
#define DWC3_SS_GEN2            2U
#define DWC3_HW_HS              GENMASK(3, 2)
#define DWC3_HS_SELECTABLE      3U
#define DWC3_HW_ENDPOINTS       GENMASK(17, 12)
#define DWC3_HW_FPGA            BIT(7)
#define DWC32_HW_BUS_WIDTH_HIGH GENMASK(9, 8)
#define DWC3_HW_RAM2_WORDS      GENMASK(31, 16)
#define DWC32_HW_MASTER         BIT(1)

/* Endpoint commands occupy four words per physical endpoint. */
#define DWC3_DEPCMDPAR2(ep)   (0xc800U + 16U * (ep))
#define DWC3_DEPCMDPAR1(ep)   (DWC3_DEPCMDPAR2(ep) + 4U)
#define DWC3_DEPCMDPAR0(ep)   (DWC3_DEPCMDPAR2(ep) + 8U)
#define DWC3_DEPCMD(ep)       (DWC3_DEPCMDPAR2(ep) + 12U)
#define DWC3_CMD_OP           GENMASK(3, 0)
#define DWC3_CMD_IRQ          BIT(8)
#define DWC3_CMD_ACTIVE       BIT(10)
#define DWC3_CMD_FORCE_REMOVE BIT(11)
#define DWC3_CMD_CLEAR_IN     BIT(11)
#define DWC3_CMD_RESULT       GENMASK(15, 12)
#define DWC3_CMD_ARGUMENT     GENMASK(31, 16)
#define DWC3_CMD_RESOURCE     GENMASK(22, 16)

enum dwc3_ep_command {
	DWC3_CMD_CONFIGURE = 1,
	DWC3_CMD_RESOURCES = 2,
	DWC3_CMD_HALT = 4,
	DWC3_CMD_UNHALT = 5,
	DWC3_CMD_START = 6,
	DWC3_CMD_UPDATE = 7,
	DWC3_CMD_END = 8,
	DWC3_CMD_BEGIN_CONFIG = 9,
};

/* Endpoint configuration parameter words 0 and 1. */
#define DWC3_CFG_TYPE        GENMASK(2, 1)
#define DWC3_CFG_MPS         GENMASK(13, 3)
#define DWC3_CFG_FIFO        GENMASK(21, 17)
#define DWC3_CFG_BURST       GENMASK(25, 22)
#define DWC3_CFG_INITIAL     0U
#define DWC3_CFG_MODIFY      BIT(31)
#define DWC3_CFG_COMPLETE    BIT(8)
#define DWC3_CFG_PROGRESS    BIT(9)
#define DWC3_CFG_NOT_READY   BIT(10)
#define DWC3_CFG_INTERVAL    GENMASK(23, 16)
#define DWC3_CFG_PHYSICAL_EP GENMASK(29, 25)

/* Event count is measured in bytes and aligned to a word. */
#define DWC3_EVENT_BYTES    GENMASK(15, 2)
#define DWC3_EVENT_BUSY     BIT(31)
#define DWC3_EVENT_MASK_IRQ BIT(31)
#define DWC3_EVENT_SIZE     GENMASK(15, 0)

/* DCFG speed codes also identify the negotiated speed in DSTS. */
#define DWC3_SPEED_CODE         GENMASK(2, 0)
#define DWC3_CODE_HS            0U
#define DWC3_CODE_FS            1U
#define DWC3_CODE_SS            4U
#define DWC3_CODE_SSP           5U
#define DWC3_DCFG_ADDRESS       GENMASK(9, 3)
#define DWC3_DCFG_PACKETS       GENMASK(21, 17)
#define DWC3_DCFG_LPM           BIT(22)
#define DWC3_DCFG_IGNORE_STREAM BIT(23)
#define DWC3_DCFG_LANES         GENMASK(31, 30)
#define DWC3_DCFG1_DIS_MST_ENH  BIT(1)
#define DWC3_DSTS_LINK          GENMASK(21, 18)
#define DWC3_DSTS_HALTED        BIT(22)
#define DWC3_DSTS_NOT_READY     BIT(29)

#define DWC3_DCTL_TEST         GENMASK(4, 1)
#define DWC3_DCTL_LINK_REQUEST GENMASK(8, 5)
#define DWC3_DCTL_INITU1ENA    BIT(10)
#define DWC3_DCTL_INITU2ENA    BIT(12)
#define DWC3_DCTL_L1_HIBER_EN  BIT(18)
#define DWC3_DCTL_KEEP_CONNECT BIT(19)
#define DWC3_DCTL_NYET         GENMASK(23, 20)
#define DWC3_DCTL_HIRD         GENMASK(28, 24)
#define DWC3_DCTL_CSFTRST      BIT(30)
#define DWC3_DCTL_RUN_STOP     BIT(31)
/* Older cores select a target link state in bits used by later LPM controls. */
#define DWC3_DCTL_TARGET       GENMASK(20, 17)

enum dwc3_link_state {
	DWC3_LINK_U0 = 0,
	DWC3_LINK_U1 = 1,
	DWC3_LINK_U2 = 2,
	DWC3_LINK_U3 = 3,
	DWC3_LINK_SS_DIS = 4,
	DWC3_LINK_RX_DET = 5,
	DWC3_LINK_RECOV = 8,
	DWC3_LINK_RESET = 14,
	DWC3_LINK_RESUME = 15,
};
#define DWC3_LINK_MASK GENMASK(3, 0)

/* FIFO depth in bus words. The later cores use one fewer depth bit. */
#define DWC3_FIFO_WORDS        GENMASK(15, 0)
#define DWC31_FIFO_WORDS       GENMASK(14, 0)
#define DWC3_BURST_TYPES       GENMASK(7, 0)
#define DWC3_BURST_INCR        BIT(0)
#define DWC3_RX_BURST          GENMASK(23, 19)
#define DWC3_TX_BURST          GENMASK(23, 16)
#define DWC3_THRESHOLD_COUNT   GENMASK(27, 24)
#define DWC3_THRESHOLD_ENABLE  BIT(29)
#define DWC31_THRESHOLD_BURST  GENMASK(20, 16)
#define DWC31_THRESHOLD_COUNT  GENMASK(25, 21)
#define DWC31_THRESHOLD_ENABLE BIT(26)

/* Clock, power and role controls. */
#define DWC3_GCTL_DSBLCLKGTNG       BIT(0)
#define DWC3_GCTL_GBLHIBERNATIONEN  BIT(1)
#define DWC3_GCTL_U2EXIT_LFPS       BIT(2)
#define DWC3_GCTL_DISSCRAMBLE       BIT(3)
#define DWC3_GCTL_SCALEDOWN         GENMASK(5, 4)
#define DWC3_GCTL_ROLE              GENMASK(13, 12)
#define DWC3_ROLE_DEVICE            2U
#define DWC3_GCTL_U2RSTECN          BIT(16)
#define DWC3_GCTL_POWER_SCALE       GENMASK(31, 19)
#define DWC3_GUCTL_REFCLKPER        GENMASK(31, 22)
#define DWC3_GFLADJ_30MHZ           GENMASK(5, 0)
#define DWC3_GFLADJ_30MHZ_SDBND_SEL BIT(7)
#define DWC3_GFLADJ_REFCLK          GENMASK(21, 8)
#define DWC3_GFLADJ_REFCLK_LPM_SEL  BIT(23)
#define DWC3_GFLADJ_240MHZDECR      GENMASK(30, 24)
#define DWC3_GFLADJ_240MHZDECR_PLS1 BIT(31)

#define DWC3_GUCTL1_PARKMODE_DISABLE_HS         BIT(16)
#define DWC3_GUCTL1_PARKMODE_DISABLE_SS         BIT(17)
#define DWC3_GUCTL1_DEV_L1_EXIT_BY_HW           BIT(24)
#define DWC3_GUCTL1_DEV_FORCE_20_CLK_FOR_30_CLK BIT(26)
#define DWC3_GUCTL1_TX_IPGAP_LINECHECK_DIS      BIT(28)
#define DWC3_GUCTL1_DEV_DECOUPLE_L1L2_EVT       BIT(31)
#define DWC3_GUCTL2_RST_ACTBITLATER             BIT(14)
#define DWC3_GUCTL2_LC_TIMER                    BIT(19)

/* PHY interface configuration. */
#define DWC3_USB2_WIDE         BIT(3)
#define DWC3_USB2_ULPI         BIT(4)
#define DWC3_USB2_SUSPEND      BIT(6)
#define DWC3_USB2_SLEEP        BIT(8)
#define DWC3_USB2_TURNAROUND   GENMASK(13, 10)
#define DWC3_USB2_EXT_VBUS     BIT(17)
#define DWC3_USB2_FREE_CLOCK   BIT(30)
#define DWC3_PIPE_DEEMPHASIS   GENMASK(2, 1)
#define DWC3_PIPE_RX_DETOPOLL  BIT(8)
#define DWC3_PIPE_LFPSFILT     BIT(9)
#define DWC3_PIPE_SUSPHY       BIT(17)
#define DWC3_PIPE_DEPOCHANGE   BIT(18)
#define DWC3_PIPE_DEP1P2P3_EN  BIT(19)
#define DWC3_PIPE_REQP1P2P3    BIT(24)
#define DWC3_PIPE_UX_EXIT_PX   BIT(27)
#define DWC3_PIPE_DISRXDETINP3 BIT(28)
#define DWC3_PIPE_U2SSINP3OK   BIT(29)

/* Device DMA format. Each descriptor starts on a 16-byte boundary. */
struct usb_dwc3_trb {
	uint32_t addr_lo;
	uint32_t addr_hi;
	uint32_t count;
	uint32_t control;
} __aligned(16);

BUILD_ASSERT(sizeof(struct usb_dwc3_trb) == 16);
BUILD_ASSERT(offsetof(struct usb_dwc3_trb, control) == 12);

#define DWC3_TRB_BYTES     GENMASK(23, 0)
#define DWC3_TRB_RESULT    GENMASK(31, 28)
#define DWC3_TRB_NEW_SETUP 2U

#define DWC3_TRB_OWNED          BIT(0)
#define DWC3_TRB_LAST           BIT(1)
#define DWC3_TRB_CHAIN          BIT(2)
#define DWC3_TRB_CONTINUE_SHORT BIT(3)
#define DWC3_TRB_KIND           GENMASK(9, 4)
#define DWC3_TRB_IRQ_SHORT      BIT(10)
#define DWC3_TRB_IRQ            BIT(11)

enum dwc3_trb_kind {
	DWC3_TRB_NORMAL = 1,
	DWC3_TRB_SETUP = 2,
	DWC3_TRB_STATUS_NO_DATA = 3,
	DWC3_TRB_STATUS_AFTER_DATA = 4,
	DWC3_TRB_DATA = 5,
	DWC3_TRB_LINK = 8,
};

/* Endpoint and device notifications share the same 32-bit event FIFO. */
#define DWC3_EVT_OTHER       BIT(0)
#define DWC3_EVT_SOURCE      GENMASK(7, 1)
#define DWC3_EVT_DEVICE_CODE GENMASK(11, 8)
#define DWC3_EVT_DEVICE_INFO GENMASK(24, 16)
#define DWC3_EVT_EP          GENMASK(5, 1)
#define DWC3_EVT_EP_CODE     GENMASK(9, 6)
#define DWC3_EVT_EP_STATUS   GENMASK(15, 12)
#define DWC3_EVT_EP_COMMAND  GENMASK(27, 24)

enum dwc3_device_event {
	DWC3_BUS_DISCONNECT = 0,
	DWC3_BUS_RESET = 1,
	DWC3_BUS_CONNECTED = 2,
	DWC3_BUS_LINK_CHANGE = 3,
	DWC3_BUS_WAKE = 4,
	DWC3_BUS_SUSPEND = 6,
	DWC3_BUS_SOF = 7,
	DWC3_BUS_ERROR = 9,
	DWC3_DEVICE_CMD_DONE = 10,
	DWC3_EVENT_OVERFLOW = 11,
};

enum dwc3_ep_event {
	DWC3_EP_DONE = 1,
	DWC3_EP_PROGRESS = 2,
	DWC3_EP_NOT_READY = 3,
	DWC3_EP_FIFO = 4,
	DWC3_EP_STREAM = 6,
	DWC3_EP_CMD_DONE = 7,
};

/* The four status bits have a different meaning for each event code. */
#define DWC3_XFER_BUS_ERROR BIT(0)
#define DWC3_XFER_SHORT     BIT(1)
#define DWC3_NRDY_DATA      1U
#define DWC3_NRDY_STATUS    2U

#define DWC3_CMD_NO_RESOURCE 1U
#define DWC3_CMD_EXPIRED     2U

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_USB_COMMON_USB_DWC3_HW */
