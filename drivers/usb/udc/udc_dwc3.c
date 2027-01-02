/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright tinyVision.ai Inc.
 * SPDX-License-Identifier: Apache-2.0
 */
#define DT_DRV_COMPAT snps_dwc3

#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>

#include <zephyr/cache.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dwc3, CONFIG_UDC_DRIVER_LOG_LEVEL);

#include "udc_common.h"

/* TRB memory buffer fields */
#define UDC_DWC3_TRB_STATUS_BUFSIZ_MASK				GENMASK(23, 0)
#define UDC_DWC3_TRB_STATUS_PCM1_MASK				GENMASK(25, 24)
#define UDC_DWC3_TRB_STATUS_PCM1_1PKT				(0x0U << 24)
#define UDC_DWC3_TRB_STATUS_PCM1_2PKT				(0x1U << 24)
#define UDC_DWC3_TRB_STATUS_PCM1_3PKT				(0x2U << 24)
#define UDC_DWC3_TRB_STATUS_PCM1_4PKT				(0x3U << 24)
#define UDC_DWC3_TRB_STATUS_TRBSTS_MASK				GENMASK(31, 28)
#define UDC_DWC3_TRB_STATUS_TRBSTS_OK				(0x0U << 28)
#define UDC_DWC3_TRB_STATUS_TRBSTS_MISSEDISOC			(0x1U << 28)
#define UDC_DWC3_TRB_STATUS_TRBSTS_SETUPPENDING			(0x2U << 28)
#define UDC_DWC3_TRB_STATUS_TRBSTS_XFERINPROGRESS		(0x4U << 28)
#define UDC_DWC3_TRB_STATUS_TRBSTS_ZLPPENDING			(0xfU << 28)
#define UDC_DWC3_TRB_CTRL_HWO					BIT(0)
#define UDC_DWC3_TRB_CTRL_LST					BIT(1)
#define UDC_DWC3_TRB_CTRL_CHN					BIT(2)
#define UDC_DWC3_TRB_CTRL_CSP					BIT(3)
#define UDC_DWC3_TRB_CTRL_TRBCTL_MASK				GENMASK(9, 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_NORMAL				(0x1U << 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_SETUP			(0x2U << 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_STATUS_2		(0x3U << 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_STATUS_3		(0x4U << 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_DATA			(0x5U << 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_ISOCHRONOUS_1			(0x6U << 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_ISOCHRONOUS_N			(0x7U << 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_LINK_TRB			(0x8U << 4)
#define UDC_DWC3_TRB_CTRL_TRBCTL_NORMAL_ZLP			(0x9U << 4)
#define UDC_DWC3_TRB_CTRL_ISP_IMI				BIT(10)
#define UDC_DWC3_TRB_CTRL_IOC					BIT(11)
#define UDC_DWC3_TRB_CTRL_PCM1_MASK				GENMASK(25, 24)
#define UDC_DWC3_TRB_CTRL_SPR					BIT(26)
#define UDC_DWC3_TRB_CTRL_SIDSOFN_MASK				GENMASK(29, 14)

/* Incomplete coverage of all fields, but suited for what this driver supports */
#define UDC_DWC3_EVT_MASK					GENMASK(11, 0)
#define UDC_DWC3_DEPEVT_EPN_MASK				GENMASK(5, 1)
#define UDC_DWC3_DEPEVT_XFERCOMPLETE(epn)			(((epn) << 1) | (0x01 << 6))
#define UDC_DWC3_DEPEVT_XFERINPROGRESS(epn)			(((epn) << 1) | (0x02 << 6))
#define UDC_DWC3_DEPEVT_XFERNOTREADY(epn)			(((epn) << 1) | (0x03 << 6))
#define UDC_DWC3_DEPEVT_RXTXFIFOEVT(epn)			(((epn) << 1) | (0x04 << 6))
#define UDC_DWC3_DEPEVT_STREAMEVT(epn)				(((epn) << 1) | (0x06 << 6))
#define UDC_DWC3_DEPEVT_EPCMDCMPLT(epn)				(((epn) << 1) | (0x07 << 6))
/* For XferNotReady */
#define UDC_DWC3_DEPEVT_STATUS_TRANSFER_ACTIVE			BIT(15)
#define UDC_DWC3_DEPEVT_STATUS_CONTROL_MASK			GENMASK(13, 12)
#define UDC_DWC3_DEPEVT_STATUS_CONTROL_SETUP			(0x0U << 12)
#define UDC_DWC3_DEPEVT_STATUS_CONTROL_DATA			(0x1U << 12)
#define UDC_DWC3_DEPEVT_STATUS_CONTROL_STATUS			(0x2U << 12)
/* For XferComplete or XferInProgress */
#define UDC_DWC3_DEPEVT_STATUS_BUSERR				BIT(0)
#define UDC_DWC3_DEPEVT_STATUS_SHORT				BIT(1)
#define UDC_DWC3_DEPEVT_STATUS_IOC				BIT(2)
/* For XferComplete */
#define UDC_DWC3_DEPEVT_STATUS_LST				BIT(3)
/* For XferInProgress */
#define UDC_DWC3_DEPEVT_STATUS_MISSED_ISOC			BIT(3)
/* For StreamEvt */
#define UDC_DWC3_DEPEVT_STATUS_STREAMFOUND			(0x1U << 12)
#define UDC_DWC3_DEPEVT_STATUS_STREAMNOTFOUND			(0x2U << 12)
#define UDC_DWC3_DEVT_DISCONNEVT				(BIT(0) | (0x0U << 8))
#define UDC_DWC3_DEVT_USBRST					(BIT(0) | (0x1U << 8))
#define UDC_DWC3_DEVT_CONNECTDONE				(BIT(0) | (0x2U << 8))
#define UDC_DWC3_DEVT_ULSTCHNG					(BIT(0) | (0x3U << 8))
#define UDC_DWC3_DEVT_WKUPEVT					(BIT(0) | (0x4U << 8))
#define UDC_DWC3_DEVT_SUSPEND					(BIT(0) | (0x6U << 8))
#define UDC_DWC3_DEVT_SOF					(BIT(0) | (0x7U << 8))
#define UDC_DWC3_DEVT_ERRTICERR					(BIT(0) | (0x9U << 8))
#define UDC_DWC3_DEVT_CMDCMPLT					(BIT(0) | (0xaU << 8))
#define UDC_DWC3_DEVT_EVNTOVERFLOW				(BIT(0) | (0xbU << 8))
#define UDC_DWC3_DEVT_VNDRDEVTSTRCVED				(BIT(0) | (0xcU << 8))

/* Device Endpoint Commands and Parameters */
#define UDC_DWC3_DEPCMDPAR2(n)					(0xc800 + 16 * (n))
#define UDC_DWC3_DEPCMDPAR1(n)					(0xc804 + 16 * (n))
#define UDC_DWC3_DEPCMDPAR0(n)					(0xc808 + 16 * (n))
#define UDC_DWC3_DEPCMD(n)					(0xc80c + 16 * (n))
/* Common fields to DEPCMD */
#define UDC_DWC3_DEPCMD_HIPRI_FORCERM				BIT(11)
#define UDC_DWC3_DEPCMD_STATUS_MASK				GENMASK(15, 12)
#define UDC_DWC3_DEPCMD_XFERRSCIDX_MASK				GENMASK(22, 16)
/* DEPCFG Command and Parameters */
#define UDC_DWC3_DEPCMD_DEPCFG					BIT(0)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_MASK			GENMASK(2, 1)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_CTRL			(0x0U << 1)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_ISOC			(0x1U << 1)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_BULK			(0x2U << 1)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_INT			(0x3U << 1)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_MPS_MASK			GENMASK(13, 3)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_FIFONUM_MASK			GENMASK(21, 17)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_BRSTSIZ_MASK			GENMASK(25, 22)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_ACTION_MASK			GENMASK(31, 30)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_ACTION_INIT			(0x0U << 30)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_ACTION_RESTORE		(0x1U << 30)
#define UDC_DWC3_DEPCMDPAR0_DEPCFG_ACTION_MODIFY		(0x2U << 30)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_INTRNUM_MASK			GENMASK(4, 0)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_XFERCMPLEN			BIT(8)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_XFERINPROGEN			BIT(9)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_XFERNRDYEN			BIT(10)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_RXTXFIFOEVTEN		BIT(11)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_STREAMEVTEN			BIT(13)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_LIMITTXDMA			BIT(15)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_BINTERVAL_MASK		GENMASK(23, 16)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_STRMCAP			BIT(24)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_EPNUMBER_MASK		GENMASK(29, 25)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_BULKBASED			BIT(30)
#define UDC_DWC3_DEPCMDPAR1_DEPCFG_FIFOBASED			BIT(31)
#define UDC_DWC3_DEPCMDPAR2_DEPCFG_EPSTATE_MASK			GENMASK(31, 0)
/* DEPXFERCFG Command and Parameters */
#define UDC_DWC3_DEPCMD_DEPXFERCFG				(0x2U << 0)
#define UDC_DWC3_DEPCMDPAR0_DEPXFERCFG_NUMXFERRES_MASK		GENMASK(15, 0)
/* Other Commands */
#define UDC_DWC3_DEPCMD_DEPGETSTATE				(0x3U << 0)
#define UDC_DWC3_DEPCMD_DEPSETSTALL				(0x4U << 0)
#define UDC_DWC3_DEPCMD_DEPCSTALL				(0x5U << 0)
#define UDC_DWC3_DEPCMD_DEPSTRTXFER				(0x6U << 0)
#define UDC_DWC3_DEPCMD_DEPUPDXFER				(0x7U << 0)
#define UDC_DWC3_DEPCMD_DEPENDXFER				(0x8U << 0)
#define UDC_DWC3_DEPCMD_DEPSTARTCFG				(0x9U << 0)
#define UDC_DWC3_DEPCMD_CMDACT					BIT(10)

/* Global USB2 (UTMI/ULPI) PHY configuration */
#define UDC_DWC3_GUSB2PHYCFG					0xC200
#define UDC_DWC3_GUSB2PHYCFG_PHYSOFTRST				BIT(31)
#define UDC_DWC3_GUSB2PHYCFG_ULPIEXTVBUSINDICATOR		BIT(18)
#define UDC_DWC3_GUSB2PHYCFG_ULPIEXTVBUSDRV			BIT(17)
#define UDC_DWC3_GUSB2PHYCFG_ULPICLKSUSM			BIT(16)
#define UDC_DWC3_GUSB2PHYCFG_ULPIAUTORES			BIT(15)
#define UDC_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK			GENMASK(13, 10)
#define UDC_DWC3_GUSB2PHYCFG_USBTRDTIM_16BIT			(5U << 10)
#define UDC_DWC3_GUSB2PHYCFG_USBTRDTIM_8BIT			(9U << 10)
#define UDC_DWC3_GUSB2PHYCFG_ENBLSLPM				BIT(8)
#define UDC_DWC3_GUSB2PHYCFG_PHYSEL				BIT(7)
#define UDC_DWC3_GUSB2PHYCFG_SUSPENDUSB20			BIT(6)
#define UDC_DWC3_GUSB2PHYCFG_FSINTF				BIT(5)
#define UDC_DWC3_GUSB2PHYCFG_ULPI_UTMI_SEL			BIT(4)
#define UDC_DWC3_GUSB2PHYCFG_PHYIF				BIT(3)
#define UDC_DWC3_GUSB2PHYCFG_TOUTCAL_MASK			GENMASK(2, 0)

/* Global USB 3.0 PIPE Control Register */
#define UDC_DWC3_GUSB3PIPECTL					0xc2c0
#define UDC_DWC3_GUSB3PIPECTL_PHYSOFTRST			BIT(31)
#define UDC_DWC3_GUSB3PIPECTL_UX_EXIT_IN_PX			BIT(27)
#define UDC_DWC3_GUSB3PIPECTL_PING_ENHANCEMENT_EN		BIT(26)
#define UDC_DWC3_GUSB3PIPECTL_U1U2EXITFAIL_TO_RECOV		BIT(25)
#define UDC_DWC3_GUSB3PIPECTL_REQUEST_P1P2P3			BIT(24)
#define UDC_DWC3_GUSB3PIPECTL_STARTXDETU3RXDET			BIT(23)
#define UDC_DWC3_GUSB3PIPECTL_DISRXDETU3RXDET			BIT(22)
#define UDC_DWC3_GUSB3PIPECTL_P1P2P3DELAY_MASK			GENMASK(21, 19)
#define UDC_DWC3_GUSB3PIPECTL_DELAYP0TOP1P2P3			BIT(18)
#define UDC_DWC3_GUSB3PIPECTL_SUSPENDENABLE			BIT(17)
#define UDC_DWC3_GUSB3PIPECTL_DATWIDTH_MASK			GENMASK(16, 15)
#define UDC_DWC3_GUSB3PIPECTL_ABORTRXDETINU2			BIT(14)
#define UDC_DWC3_GUSB3PIPECTL_SKIPRXDET				BIT(13)
#define UDC_DWC3_GUSB3PIPECTL_LFPSP0ALGN			BIT(12)
#define UDC_DWC3_GUSB3PIPECTL_P3P2TRANOK			BIT(11)
#define UDC_DWC3_GUSB3PIPECTL_P3EXSIGP2				BIT(10)
#define UDC_DWC3_GUSB3PIPECTL_LFPSFILT				BIT(9)
#define UDC_DWC3_GUSB3PIPECTL_TXSWING				BIT(6)
#define UDC_DWC3_GUSB3PIPECTL_TXMARGIN_MASK			GENMASK(5, 3)
#define UDC_DWC3_GUSB3PIPECTL_TXDEEMPHASIS_MASK			GENMASK(2, 1)
#define UDC_DWC3_GUSB3PIPECTL_ELASTICBUFFERMODE			BIT(0)

/* USB Device Configuration Register */
#define UDC_DWC3_DCFG						0xc700
#define UDC_DWC3_DCFG_IGNORESTREAMPP				BIT(23)
#define UDC_DWC3_DCFG_LPMCAP					BIT(22)
#define UDC_DWC3_DCFG_NUMP_MASK					GENMASK(21, 17)
#define UDC_DWC3_DCFG_INTRNUM_MASK				GENMASK(16, 12)
#define UDC_DWC3_DCFG_PERFRINT_MASK				GENMASK(11, 10)
#define UDC_DWC3_DCFG_PERFRINT_80				(0x0U << 10)
#define UDC_DWC3_DCFG_PERFRINT_85				(0x1U << 10)
#define UDC_DWC3_DCFG_PERFRINT_90				(0x2U << 10)
#define UDC_DWC3_DCFG_PERFRINT_95				(0x3U << 10)
#define UDC_DWC3_DCFG_DEVADDR_MASK				GENMASK(9, 3)
#define UDC_DWC3_DCFG_DEVSPD_MASK				GENMASK(2, 0)
#define UDC_DWC3_DCFG_DEVSPD_SUPER_SPEED			(0x4U << 0)
#define UDC_DWC3_DCFG_DEVSPD_HIGH_SPEED				(0x0U << 0)
#define UDC_DWC3_DCFG_DEVSPD_FULL_SPEED				(0x1U << 0)

/* Global SoC Bus Configuration Register */
#define UDC_DWC3_GSBUSCFG0					0xc100
#define UDC_DWC3_GSBUSCFG0_DATRDREQINFO				GENMASK(31, 28)
#define UDC_DWC3_GSBUSCFG0_DESRDREQINFO				GENMASK(27, 24)
#define UDC_DWC3_GSBUSCFG0_DATWRREQINFO				GENMASK(23, 20)
#define UDC_DWC3_GSBUSCFG0_DESWRREQINFO				GENMASK(19, 16)
#define UDC_DWC3_GSBUSCFG0_DATBIGEND				BIT(11)
#define UDC_DWC3_GSBUSCFG0_DESBIGEND				BIT(10)
#define UDC_DWC3_GSBUSCFG0_INCR256BRSTENA			BIT(7)
#define UDC_DWC3_GSBUSCFG0_INCR128BRSTENA			BIT(6)
#define UDC_DWC3_GSBUSCFG0_INCR64BRSTENA			BIT(5)
#define UDC_DWC3_GSBUSCFG0_INCR32BRSTENA			BIT(4)
#define UDC_DWC3_GSBUSCFG0_INCR16BRSTENA			BIT(3)
#define UDC_DWC3_GSBUSCFG0_INCR8BRSTENA				BIT(2)
#define UDC_DWC3_GSBUSCFG0_INCR4BRSTENA				BIT(1)
#define UDC_DWC3_GSBUSCFG0_INCRBRSTENA				BIT(0)

/* Global Tx Threshold Control Register */
#define UDC_DWC3_GTXTHRCFG					0xc108
#define UDC_DWC3_GTXTHRCFG_USBTXPKTCNTSEL			BIT(29)
#define UDC_DWC3_GTXTHRCFG_USBTXPKTCNT_MASK			GENMASK(27, 24)
#define UDC_DWC3_GTXTHRCFG_USBMAXTXBURSTSIZE_MASK		GENMASK(23, 16)

/* Global control register */
#define UDC_DWC3_GCTL						0xc110
#define UDC_DWC3_GCTL_PWRDNSCALE_MASK				GENMASK(31, 19)
#define UDC_DWC3_GCTL_MASTERFILTBYPASS				BIT(18)
#define UDC_DWC3_GCTL_BYPSSETADDR				BIT(17)
#define UDC_DWC3_GCTL_U2RSTECN					BIT(16)
#define UDC_DWC3_GCTL_FRMSCLDWN_MASK				GENMASK(15, 14)
#define UDC_DWC3_GCTL_PRTCAPDIR_MASK				GENMASK(13, 12)
#define UDC_DWC3_GCTL_PRTCAPDIR_HOST				(0x1U  << 12)
#define UDC_DWC3_GCTL_PRTCAPDIR_DEVICE				(0x2U  << 12)
#define UDC_DWC3_GCTL_CORESOFTRESET				BIT(11)
#define UDC_DWC3_GCTL_DEBUGATTACH				BIT(8)
#define UDC_DWC3_GCTL_RAMCLKSEL_MASK				GENMASK(7, 6)
#define UDC_DWC3_GCTL_SCALEDOWN_MASK				GENMASK(5, 4)
#define UDC_DWC3_GCTL_DISSCRAMBLE				BIT(3)
#define UDC_DWC3_GCTL_DSBLCLKGTNG				BIT(0)

/* Global User Control Register */
#define UDC_DWC3_GUCTL						0xc12c
#define UDC_DWC3_GUCTL_NOEXTRDL					BIT(21)
#define UDC_DWC3_GUCTL_PSQEXTRRESSP_MASK			GENMASK(20, 18)
#define UDC_DWC3_GUCTL_PSQEXTRRESSP_EN				BIT(18)
#define UDC_DWC3_GUCTL_SPRSCTRLTRANSEN				BIT(17)
#define UDC_DWC3_GUCTL_RESBWHSEPS				BIT(16)
#define UDC_DWC3_GUCTL_CMDEVADDR				BIT(15)
#define UDC_DWC3_GUCTL_USBHSTINAUTORETRYEN			BIT(14)
#define UDC_DWC3_GUCTL_DTCT_MASK				GENMASK(10, 9)
#define UDC_DWC3_GUCTL_DTFT_MASK				GENMASK(8, 0)

/* Global User Control Register 2 */
#define UDC_DWC3_GUCTL2						0xc19c
#define UDC_DWC3_GUCTL2_EN_HP_PM_TIMER				GENMASK(25, 19)
#define UDC_DWC3_GUCTL2_NOLOWPWRDUR				GENMASK(18, 15)
#define UDC_DWC3_GUCTL2_RST_ACTBITLATER				BIT(14)
#define UDC_DWC3_GUCTL2_ENABLEEPCACHEEVICT			BIT(12)
#define UDC_DWC3_GUCTL2_DISABLECFC				BIT(11)
#define UDC_DWC3_GUCTL2_RXPINGDURATION				GENMASK(10, 5)
#define UDC_DWC3_GUCTL2_TXPINGDURATION				GENMASK(4, 0)

/* USB Device Control register */
#define UDC_DWC3_DCTL						0xc704
#define UDC_DWC3_DCTL_RUNSTOP					BIT(31)
#define UDC_DWC3_DCTL_CSFTRST					BIT(30)
#define UDC_DWC3_DCTL_HIRDTHRES_4				BIT(28)
#define UDC_DWC3_DCTL_HIRDTHRES_TIME_MASK			GENMASK(27, 24)
#define UDC_DWC3_DCTL_APPL1RES					BIT(23)
#define UDC_DWC3_DCTL_LPM_NYET_THRES_MASK			GENMASK(23, 20)
#define UDC_DWC3_DCTL_KEEPCONNECT				BIT(19)
#define UDC_DWC3_DCTL_L1HIBERNATIONEN				BIT(18)
#define UDC_DWC3_DCTL_CRS					BIT(17)
#define UDC_DWC3_DCTL_CSS					BIT(16)
#define UDC_DWC3_DCTL_INITU2ENA					BIT(12)
#define UDC_DWC3_DCTL_ACCEPTU2ENA				BIT(11)
#define UDC_DWC3_DCTL_INITU1ENA					BIT(10)
#define UDC_DWC3_DCTL_ACCEPTU1ENA				BIT(9)
#define UDC_DWC3_DCTL_ULSTCHNGREQ_MASK				GENMASK(8, 5)
#define UDC_DWC3_DCTL_ULSTCHNGREQ_REMOTEWAKEUP			(0x8 << 5)
#define UDC_DWC3_DCTL_TSTCTL_MASK				GENMASK(4, 1)

/* USB Device Event Enable Register */
#define UDC_DWC3_DEVTEN						0xc708
#define UDC_DWC3_DEVTEN_INACTTIMEOUTRCVEDEN			BIT(13)
#define UDC_DWC3_DEVTEN_VNDRDEVTSTRCVEDEN			BIT(12)
#define UDC_DWC3_DEVTEN_EVNTOVERFLOWEN				BIT(11)
#define UDC_DWC3_DEVTEN_CMDCMPLTEN				BIT(10)
#define UDC_DWC3_DEVTEN_ERRTICERREN				BIT(9)
#define UDC_DWC3_DEVTEN_SOFEN					BIT(7)
#define UDC_DWC3_DEVTEN_EOPFEN					BIT(6)
#define UDC_DWC3_DEVTEN_HIBERNATIONREQEVTEN			BIT(5)
#define UDC_DWC3_DEVTEN_WKUPEVTEN				BIT(4)
#define UDC_DWC3_DEVTEN_ULSTCNGEN				BIT(3)
#define UDC_DWC3_DEVTEN_CONNECTDONEEN				BIT(2)
#define UDC_DWC3_DEVTEN_USBRSTEN				BIT(1)
#define UDC_DWC3_DEVTEN_DISCONNEVTEN				BIT(0)

/* USB Device Event Register */

/* Endpoint Global Event Buffer Address (64-bit) */
#define UDC_DWC3_GEVNTADR(n)					(0xc400 + 16 * (n))
#define UDC_DWC3_GEVNTADR_LO(n)					(0xc400 + 16 * (n))
#define UDC_DWC3_GEVNTADR_HI(n)					(0xc404 + 16 * (n))

/* Endpoint Global Event Buffer Size */
#define UDC_DWC3_GEVNTSIZ(n)					(0xc408 + 16 * (n))
#define UDC_DWC3_GEVNTSIZ_EVNTINTRPTMASK			BIT(31)

/* Endpoint Global Event Buffer Count (of valid event) */
#define UDC_DWC3_GEVNTCOUNT(n)					(0xc40c + 16 * (n))
#define UDC_DWC3_GEVNTCOUNT_EVNT_HANDLER_BUSY			BIT(31)
#define UDC_DWC3_GEVNTCOUNT_EVNTCOUNT_MASK			GENMASK(15, 0)

/* USB Device Active USB Endpoint Enable */
#define UDC_DWC3_DALEPENA					0xC720
#define UDC_DWC3_DALEPENA_USBACTEP(n)				BIT(n)

/* USB Device Core Identification and Release Number Register */
#define UDC_DWC3_GCOREID					0xC120
#define UDC_DWC3_GCOREID_CORE_VALUE				0x5533
#define UDC_DWC3_GCOREID_CORE_MASK				GENMASK(31, 16)
#define UDC_DWC3_GCOREID_REL_MASK				GENMASK(15, 0)

/* USB Globa Status register */
#define UDC_DWC3_GSTS						0xc118
#define UDC_DWC3_GSTS_CBELT_MASK				GENMASK(31, 20)
#define UDC_DWC3_GSTS_SSIC_IP					BIT(11)
#define UDC_DWC3_GSTS_OTG_IP					BIT(10)
#define UDC_DWC3_GSTS_BC_IP					BIT(9)
#define UDC_DWC3_GSTS_ADP_IP					BIT(8)
#define UDC_DWC3_GSTS_HOST_IP					BIT(7)
#define UDC_DWC3_GSTS_DEVICE_IP					BIT(6)
#define UDC_DWC3_GSTS_CSRTIMEOUT				BIT(5)
#define UDC_DWC3_GSTS_BUSERRADDRVLD				BIT(4)
#define UDC_DWC3_GSTS_CURMOD_MASK				GENMASK(1, 0)

/* USB Global TX FIFO Size register */
#define UDC_DWC3_GTXFIFOSIZ(n)					(0xc300 + 4 * (n))
#define UDC_DWC3_GTXFIFOSIZ_TXFSTADDR_MASK			GENMASK(31, 16)
#define UDC_DWC3_GTXFIFOSIZ_TXFDEP_MASK				GENMASK(15, 0)

/* USB Global RX FIFO Size register */
#define UDC_DWC3_GRXFIFOSIZ(n)					(0xc380 + 4 * (n))
#define UDC_DWC3_GRXFIFOSIZ_RXFSTADDR_MASK			GENMASK(31, 16)
#define UDC_DWC3_GRXFIFOSIZ_RXFDEP_MASK				GENMASK(15, 0)

/* USB Bus Error Address registers */
#define UDC_DWC3_GBUSERRADDR					0xc130
#define UDC_DWC3_GBUSERRADDR_LO					0xc130
#define UDC_DWC3_GBUSERRADDR_HI					0xc134

/* USB Controller Debug register */
#define UDC_DWC3_CTLDEBUG					0xe000
#define UDC_DWC3_CTLDEBUG_LO					0xe000
#define UDC_DWC3_CTLDEBUG_HI					0xe004

/* USB Analyzer Trace register */
#define UDC_DWC3_ANALYZERTRACE					0xe008

/* USB Global Debug Queue/FIFO Space Available register */
#define UDC_DWC3_GDBGFIFOSPACE					0xc160
#define UDC_DWC3_GDBGFIFOSPACE_AVAILABLE_MASK			GENMASK(31, 16)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_MASK			GENMASK(8, 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_TXQ			(0x0U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_RXQ			(0x1U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_TXREQQ			(0x2U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_RXREQQ			(0x3U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_RXINFOQ		(0x4U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_PROTOCOLSTATUSQ	(0x5U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_DESCFETCHQ		(0x6U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_WREVENTQ		(0x7U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUETYPE_AUXEVENTQ		(0x8U << 5)
#define UDC_DWC3_GDBGFIFOSPACE_QUEUENUM_MASK			GENMASK(4, 0)

/* USB Global Debug LTSSM register */
#define UDC_DWC3_GDBGLTSSM					0xc164

/* Global Debug LNMCC Register */
#define UDC_DWC3_GDBGLNMCC					0xc168

/* Global Debug BMU Register */
#define UDC_DWC3_GDBGBMU					0xc16c

/* Global Debug LSP MUX Register - Device*/
#define UDC_DWC3_GDBGLSPMUX_DEV					0xc170

/* Global Debug LSP MUX Register - Host */
#define UDC_DWC3_GDBGLSPMUX_HST					0xc170

/* Global Debug LSP Register */
#define UDC_DWC3_GDBGLSP					0xc174

/* Global Debug Endpoint Information Register 0 */
#define UDC_DWC3_GDBGEPINFO0					0xc178

/* Global Debug Endpoint Information Register 1 */
#define UDC_DWC3_GDBGEPINFO1					0xc17c

/* U3 Root Hub Debug Register */
#define UDC_DWC3_BU3RHBDBG0					0xd800

/* USB Device Status register */
#define UDC_DWC3_DSTS						0xC70C
#define UDC_DWC3_DSTS_DCNRD					BIT(29)
#define UDC_DWC3_DSTS_SRE					BIT(28)
#define UDC_DWC3_DSTS_RSS					BIT(25)
#define UDC_DWC3_DSTS_SSS					BIT(24)
#define UDC_DWC3_DSTS_COREIDLE					BIT(23)
#define UDC_DWC3_DSTS_DEVCTRLHLT				BIT(22)
#define UDC_DWC3_DSTS_USBLNKST_MASK				GENMASK(21, 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_U0				(0x0U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_U1				(0x1U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_U2				(0x2U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_U3				(0x3U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_SS_DIS			(0x4U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_RX_DET			(0x5U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_SS_INACT			(0x6U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_POLL			(0x7U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_RECOV			(0x8U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_HRESET			(0x9U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_CMPLY			(0xaU << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_LPBK			(0xbU << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB3_RESET_RESUME		(0xfU << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB2_ON_STATE			(0x0U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB2_SLEEP_STATE			(0x2U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB2_SUSPEND_STATE		(0x3U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB2_DISCONNECTED		(0x4U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB2_EARLY_SUSPEND		(0x5U << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB2_RESET			(0xeU << 18)
#define UDC_DWC3_DSTS_USBLNKST_USB2_RESUME			(0xfU << 18)
#define UDC_DWC3_DSTS_RXFIFOEMPTY				BIT(17)
#define UDC_DWC3_DSTS_SOFFN_MASK				GENMASK(16, 3)
#define UDC_DWC3_DSTS_CONNECTSPD_MASK				GENMASK(2, 0)
#define UDC_DWC3_DSTS_CONNECTSPD_HS				(0x0U << 0)
#define UDC_DWC3_DSTS_CONNECTSPD_FS				(0x1U << 0)
#define UDC_DWC3_DSTS_CONNECTSPD_SS				(0x4U << 0)

/* Device Generic Command and Parameter */
#define UDC_DWC3_DGCMDPAR					0xc710
#define UDC_DWC3_DGCMD						0xc714
#define UDC_DWC3_DGCMD_STATUS_MASK				GENMASK(15, 12)
#define UDC_DWC3_DGCMD_STATUS_ERR				(1U << 12)
#define UDC_DWC3_DGCMD_STATUS_OK				(0U << 12)
#define UDC_DWC3_DGCMD_ACT					BIT(10)
#define UDC_DWC3_DGCMD_IOC					BIT(8)
#define UDC_DWC3_DGCMD_MASK					GENMASK(7, 0)
/* EXITLATENCY command and parameters */
#define UDC_DWC3_DGCMD_EXITLATENCY				(2U << 0)
/* Other Commands and Parameters */
#define UDC_DWC3_DGCMD_LINKFUNCTION				(1U << 0)
#define UDC_DWC3_DGCMD_WAKENOTIFNUM				(3U << 0)
#define UDC_DWC3_DGCMD_FIFOFLUSHONE				(9U << 0)
#define UDC_DWC3_DGCMD_FIFOFLUSHALL				(10U << 0)
#define UDC_DWC3_DGCMD_ENDPOINTNRDY				(12U << 0)
#define UDC_DWC3_DGCMD_LOOPBACKTEST				(16U << 0)
#define UDC_DWC3_DGCMD_ROLEREQUEST				(6U << 0)

/* Hardware parameters */
#define UDC_DWC3_GHWPARAMS0					0xc140
#define UDC_DWC3_GHWPARAMS1					0xc144
#define UDC_DWC3_GHWPARAMS2					0xc148
#define UDC_DWC3_GHWPARAMS3					0xc14c
#define UDC_DWC3_GHWPARAMS3_CACHE_TOTAL_XFER_RESOURCES_MASK	GENMASK(30, 23)
#define UDC_DWC3_GHWPARAMS3_NUM_IN_EPS_MASK			GENMASK(22, 18)
#define UDC_DWC3_GHWPARAMS3_NUM_EPS_MASK			GENMASK(17, 12)
#define UDC_DWC3_GHWPARAMS4					0xc150
#define UDC_DWC3_GHWPARAMS4_BMU_LSP_DEPTH_MASK			GENMASK(31, 28)
#define UDC_DWC3_GHWPARAMS4_BMU_PTL_DEPTH_M1_MASK		GENMASK(27, 24)
#define UDC_DWC3_GHWPARAMS4_CACHE_TRBS_PER_TRANSFER_MASK	GENMASK(5, 0)
#define UDC_DWC3_GHWPARAMS5					0xc154
#define UDC_DWC3_GHWPARAMS5_DFQ_FIFO_DEPTH_MASK			GENMASK(27, 22)
#define UDC_DWC3_GHWPARAMS5_DWQ_FIFO_DEPTH_MASK			GENMASK(21, 16)
#define UDC_DWC3_GHWPARAMS5_TXQ_FIFO_DEPTH_MASK			GENMASK(15, 10)
#define UDC_DWC3_GHWPARAMS5_RXQ_FIFO_DEPTH_MASK			GENMASK(9, 4)
#define UDC_DWC3_GHWPARAMS5_BMU_BUSGM_DEPTH_MASK		GENMASK(3, 0)
#define UDC_DWC3_GHWPARAMS6					0xc158
#define UDC_DWC3_GHWPARAMS6_RAM0_DEPTH_MASK			GENMASK(31, 16)
#define UDC_DWC3_GHWPARAMS6_PSQ_FIFO_DEPTH_MASK			GENMASK(5, 0)
#define UDC_DWC3_GHWPARAMS7					0xc15c
#define UDC_DWC3_GHWPARAMS7_RAM2_DEPTH_MASK			GENMASK(31, 16)
#define UDC_DWC3_GHWPARAMS7_RAM1_DEPTH_MASK			GENMASK(15, 0)
#define UDC_DWC3_GHWPARAMS8					0xc600

/* Helper macros */
#define LO32(n)			((uint32_t)((uint64_t)(n) & 0xffffffffU))
#define HI32(n)			((uint32_t)((uint64_t)(n) >> 32))

#define MAX_ENDPOINTS			32
#define MAX_PACKET_SIZE			1024
#define ENDPOINT_COMMAND_TIMEOUT	K_MSEC(100)
#define SOFT_RESET_TIMEOUT		K_MSEC(100)
#define NORMAL_EP(n, fn) fn((n) + 2)

/*
 * Indexes matching the "device-speed" devicetree property values.
 */
enum {
	UDC_DWC3_SPEED_IDX_FULL_SPEED = 1,
	UDC_DWC3_SPEED_IDX_HIGH_SPEED = 2,
	UDC_DWC3_SPEED_IDX_SUPER_SPEED = 3,
};

/*
 * USB2 PHY configured in devicetree
 */
enum {
	UDC_DWC3_USB2_PHY_TYPE_NONE,
	UDC_DWC3_USB2_PHY_TYPE_UTMI,
	UDC_DWC3_USB2_PHY_TYPE_UTMI_WIDE,
};

/*
 * Runtime flags
 */
enum udc_dwc3_ctrl_type {
	UDC_DWC3_CTRL_SETUP = 1,
	UDC_DWC3_CTRL_DATA_IN,
	UDC_DWC3_CTRL_STATUS_IN,
	UDC_DWC3_CTRL_DATA_OUT,
	UDC_DWC3_CTRL_STATUS_OUT,
};

/*
 * One DMA transaction request passed from the CPU to the DWC3 core.
 *
 * This structure is described by the datasheet of DWC3 and shared between the hardware and
 * software driver. If the architecture involves cache, it must be flushed before accessing
 * this memory region.
 */
struct udc_dwc3_trb {
	uint32_t addr_lo;
	uint32_t addr_hi;
	uint32_t status;
	uint32_t ctrl;
} __packed __aligned(16);

/*
 * Controller configuration items that can remain in non-volatile memory
 */
struct udc_dwc3_config {
	DEVICE_MMIO_NAMED_ROM(base);
	/* USB endpoints data */
	struct udc_dwc3_ep_data *ep_data;
	/* Pointer to the DMA-accessible buffer of TRBs and its size */
	struct udc_dwc3_trb (*trb_buf)[CONFIG_UDC_DWC3_TRB_NUM];
	/* Pointers to event buffer fetched by DWC3 with DMA */
	volatile uint32_t *evt_buf;
	/* USB2 PHY type, if any */
	uint8_t usb2_phy_type;
	/* Data used by vendor-specific functions ("quirks") */
	const void *quirk_config;
	void *quirk_data;
	const struct udc_dwc3_quirk_functions *quirk_functions;
	/* IRQ management functions */
	void (*irq_enable_func)(void);
	void (*irq_disable_func)(void);
	/* Clock peripheral */
#if DT_ANY_COMPAT_HAS_PROP_STATUS_OKAY(snps_dwc3, clocks)
	const struct device *clock_dev;
	clock_control_subsys_t clock_id;
#endif
};

/*
 * All data specific to one endpoint for use by the driver.
 */
struct udc_dwc3_ep_data {
	/* Allow to cast a pointer between ep_data and ep_cfg */
	struct udc_ep_config cfg;
	/* Endpoint number (physical address): the logical address is on ep_cfg */
	uint8_t epn;
	/* A work queue entry to process the buffers to submit on that endpoint */
	struct k_work work;
	/* Buffers effectively submitted to the hardware */
	struct k_fifo active;
	/* Point back to the device for work queues */
	const struct device *dev;
	/* Buffer of TRB structures, with index matching the position in the net_buf buffers */
	struct udc_dwc3_trb *trb_buf;
	/* Index of the next TRB to receive data in the TRB ring, Link TRB excluded */
	uint32_t head;
	uint32_t tail;
	/* A flag to tell when the ring buffer is full */
	bool full;
	/* Given by the hardware for use in endpoint commands */
	uint32_t xferrscidx;
};

/*
 * Data of each instance of the driver, that can be read and written to.
 *
 * Accessed via "udc_get_private(dev)".
 */
struct udc_dwc3_data {
	DEVICE_MMIO_NAMED_RAM(base);
	/* Index within trb where to queue new TRBs */
	uint32_t evt_next;
	/* Back-reference to parent */
	const struct device *dev;
	/* Dispatch from IRQ events to workqueue jobs */
	struct k_work event_work;
	/* First endpoint to be configured */
	uint8_t first_ep;
	/* Next expected control transfer */
	enum udc_dwc3_ctrl_type expected_ctrl_type;
	/* Record last received setup packet locally */
	struct usb_setup_packet last_setup;
};

/*
 * Vendor quirks
 *
 * Definition of vendor-specific functions that can be overwritten on a per-SoC basis.
 */

struct udc_dwc3_quirk_functions {
	int (*preinit)(const struct device *const dev);
	int (*init)(const struct device *const dev);
	int (*enable)(const struct device *const dev);
	int (*disable)(const struct device *const dev);
	int (*shutdown)(const struct device *const dev);
};

/* Helper for accessing vendor quirks */
#define UDC_DWC3_QUIRK_CFG(dev)  (((const struct udc_dwc3_config *)((dev)->config))->quirk_config)
#define UDC_DWC3_QUIRK_DATA(dev) (((const struct udc_dwc3_config *)((dev)->config))->quirk_data)

#define DEV_CFG(dev)  ((const struct udc_dwc3_config *)((dev)->config))
#define DEV_DATA(dev) ((struct udc_dwc3_data *)udc_get_private(dev))

#define UDC_DWC3_GUSB2PHYCFG_U2_FREECLK_EXISTS BIT(30)

#if DT_HAS_COMPAT_STATUS_OKAY(rockchip_rk3588_dwc3)
#include "udc_dwc3_rk3588.h"
#endif

#ifndef UDC_DWC3_QUIRK_DEFINE
#define UDC_DWC3_QUIRK_DEFINE(n)						\
	static void *udc_dwc3_quirk_data_##n;					\
	static const void *udc_dwc3_quirk_config_##n;				\
	static const struct udc_dwc3_quirk_functions udc_dwc3_quirk_functions_##n;
#endif

/* Wrapper functions that fallback to returning 0 if no quirk is needed */
#define UDC_DWC3_QUIRK_FUNC_DEFINE(fn)						\
	static inline int udc_dwc3_quirk_##fn(const struct device *const dev)	\
	{									\
		const struct udc_dwc3_config *const cfg = dev->config;		\
										\
		if (cfg->quirk_functions != NULL &&				\
		    cfg->quirk_functions->fn != NULL) {				\
			LOG_ERR("Vendor function %s() failed", #fn);		\
			return cfg->quirk_functions->fn(dev);			\
		}								\
										\
		return 0;							\
	}

UDC_DWC3_QUIRK_FUNC_DEFINE(preinit);
UDC_DWC3_QUIRK_FUNC_DEFINE(init);
UDC_DWC3_QUIRK_FUNC_DEFINE(enable);
UDC_DWC3_QUIRK_FUNC_DEFINE(disable);
UDC_DWC3_QUIRK_FUNC_DEFINE(shutdown);

static int udc_dwc3_ep_disable(const struct device *const dev, struct udc_ep_config *const ep_cfg);
static int udc_dwc3_ep_resume(const struct device *const dev,
			      struct udc_dwc3_ep_data *const ep_data);

/* Shut down the controller completely  */
static int udc_dwc3_shutdown(const struct device *const dev)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	int ret;

	cfg->irq_disable_func();

	ret = udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
	if (ret != 0) {
		LOG_ERR("Failed to disable control endpoint");
		return ret;
	}

	ret = udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);
	if (ret != 0) {
		LOG_ERR("Failed to disable control endpoint");
		return ret;
	}

	ret = udc_dwc3_quirk_shutdown(dev);
	if (ret != 0) {
		return ret;
	}

	return 0;
}

static void udc_dwc3_lock(const struct device *const dev)
{
	udc_lock_internal(dev, K_FOREVER);
}

static void udc_dwc3_unlock(const struct device *const dev)
{
	udc_unlock_internal(dev);
}

/*
 * Commands
 *
 * The DEPCMD register acts as a command interface, where a command number
 * is written along with parameters, an action is performed and a CMDACT bit
 * is reset whenever the command completes.
 */

static int udc_dwc3_depcmd(const struct device *const dev,
			   const uint32_t addr, const uint32_t cmd,
			   uint32_t *xferrscidx)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	k_timepoint_t end = sys_timepoint_calc(ENDPOINT_COMMAND_TIMEOUT);
	uint32_t reg;
	uint32_t prev_reg;
	int ret = 0;

	/* Backup the previous state */
	prev_reg = sys_read32(base + UDC_DWC3_GUSB2PHYCFG);

	/* Disable everything that could hold the command back */
	/* TODO: only run if running at USB2, not needed when running at USB3 */
	reg = sys_read32(base + UDC_DWC3_GUSB2PHYCFG);
	reg &= ~UDC_DWC3_GUSB2PHYCFG_ENBLSLPM;
	reg &= ~UDC_DWC3_GUSB2PHYCFG_SUSPENDUSB20;
	sys_write32(reg, base + UDC_DWC3_GUSB2PHYCFG);

	sys_write32(cmd | UDC_DWC3_DEPCMD_CMDACT, base + addr);

	do {
		reg = sys_read32(base + addr);

		if (sys_timepoint_expired(end)) {
			LOG_ERR("Command expired");
			ret = -ETIMEDOUT;
			goto end;
		}
	} while ((reg & UDC_DWC3_DEPCMD_CMDACT) != 0);

	LOG_DBG("Endpoint command 0x%x (addr 0x%x) done, status 0x%08x", cmd, addr, reg);

	if (xferrscidx != NULL) {
		*xferrscidx = FIELD_GET(UDC_DWC3_DEPCMD_XFERRSCIDX_MASK, reg);
	}

end:
	sys_write32(prev_reg, base + UDC_DWC3_GUSB2PHYCFG);
	return ret;
}

static int udc_dwc3_depcmd_ep_config(const struct device *const dev,
				     struct udc_dwc3_ep_data *const ep_data)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	uint32_t param0 = 0;
	uint32_t param1 = 0;
	int ret;

	LOG_INF("Configuring endpoint 0x%02x with wMaxPacketSize=%u",
		ep_data->cfg.addr, ep_data->cfg.mps);

	if (ep_data->cfg.stat.enabled) {
		LOG_DBG("UDC_DWC3_DEPCMDPAR0_DEPCFG_ACTION_MODIFY");
		param0 |= UDC_DWC3_DEPCMDPAR0_DEPCFG_ACTION_MODIFY;
	} else {
		LOG_DBG("UDC_DWC3_DEPCMDPAR0_DEPCFG_ACTION_INIT");
		param0 |= UDC_DWC3_DEPCMDPAR0_DEPCFG_ACTION_INIT;
	}

	switch (ep_data->cfg.attributes & USB_EP_TRANSFER_TYPE_MASK) {
	case USB_EP_TYPE_CONTROL:
		param0 |= UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_CTRL;
		break;
	case USB_EP_TYPE_BULK:
		param0 |= UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_BULK;
		break;
	case USB_EP_TYPE_INTERRUPT:
		param0 |= UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_INT;
		break;
	case USB_EP_TYPE_ISO:
		param0 |= UDC_DWC3_DEPCMDPAR0_DEPCFG_EPTYPE_ISOC;
		break;
	default:
		LOG_ERR("Unknown endpoint type in attributes 0x%02x", ep_data->cfg.attributes);
	}

	/* Max Packet Size according to the USB descriptor configuration */
	param0 |= FIELD_PREP(UDC_DWC3_DEPCMDPAR0_DEPCFG_MPS_MASK, ep_data->cfg.mps);

	/* Burst Size of a single packet per burst (encoded as '0'): no burst */
	param0 |= FIELD_PREP(UDC_DWC3_DEPCMDPAR0_DEPCFG_BRSTSIZ_MASK, 15);

	/* Set the FIFO number, must be 0 for all OUT EPs */
	if (USB_EP_DIR_IS_IN(ep_data->cfg.addr)) {
		param0 |= FIELD_PREP(UDC_DWC3_DEPCMDPAR0_DEPCFG_FIFONUM_MASK,
				     ep_data->cfg.addr & 0x7f);
	}

	/* Per-endpoint events */
	param1 |= UDC_DWC3_DEPCMDPAR1_DEPCFG_XFERINPROGEN;
	param1 |= UDC_DWC3_DEPCMDPAR1_DEPCFG_XFERCMPLEN;
	if (USB_EP_GET_IDX(ep_data->cfg.addr) == 0) {
		param1 |= UDC_DWC3_DEPCMDPAR1_DEPCFG_XFERNRDYEN;
	}

	/* This is the usb protocol endpoint number, but the data encoding
	 * we chose for physical endpoint number is the same as this register
	 */
	param1 |= FIELD_PREP(UDC_DWC3_DEPCMDPAR1_DEPCFG_EPNUMBER_MASK, ep_data->epn);

	sys_write32(param0, base + UDC_DWC3_DEPCMDPAR0(ep_data->epn));
	sys_write32(param1, base + UDC_DWC3_DEPCMDPAR1(ep_data->epn));

	ret = udc_dwc3_depcmd(dev, UDC_DWC3_DEPCMD(ep_data->epn), UDC_DWC3_DEPCMD_DEPCFG, NULL);
	if (ret != 0) {
		LOG_ERR("Failed to configure endpoint 0x%02x: %d",
			ep_data->cfg.addr, ret);
		return ret;
	}

	LOG_DBG("DepCfg done: ep=0x%02x", ep_data->cfg.addr);
	return 0;
}

static int udc_dwc3_depcmd_ep_xfer_config(const struct device *const dev,
					   struct udc_dwc3_ep_data *const ep_data)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	uint32_t reg;
	int ret;

	reg = FIELD_PREP(UDC_DWC3_DEPCMDPAR0_DEPXFERCFG_NUMXFERRES_MASK, 1);
	sys_write32(reg, base + UDC_DWC3_DEPCMDPAR0(ep_data->epn));

	ret = udc_dwc3_depcmd(dev, UDC_DWC3_DEPCMD(ep_data->epn),
			      UDC_DWC3_DEPCMD_DEPXFERCFG, NULL);
	if (ret != 0) {
		LOG_ERR("Failed to configure transfers for endpoint 0x%02x: %d",
			ep_data->cfg.addr, ret);
		return ret;
	}

	LOG_DBG("DepXferConfig done: ep=0x%02x", ep_data->cfg.addr);
	return 0;
}

static int udc_dwc3_depcmd_set_stall(const struct device *const dev,
				      struct udc_dwc3_ep_data *const ep_data)
{
	int ret;

	ret = udc_dwc3_depcmd(dev, UDC_DWC3_DEPCMD(ep_data->epn),
			      UDC_DWC3_DEPCMD_DEPSETSTALL, NULL);
	if (ret != 0) {
		LOG_ERR("Failed to clear stall for endpoint 0x%02x: %d",
			ep_data->cfg.addr, ret);
		return ret;
	}

	LOG_DBG("DepSetStall done: ep=0x%02x", ep_data->cfg.addr);
	return 0;
}

static int udc_dwc3_depcmd_clear_stall(const struct device *const dev,
					struct udc_dwc3_ep_data *const ep_data,
					uint32_t flags)
{
	int ret;

	flags |= UDC_DWC3_DEPCMD_DEPCSTALL;

	ret = udc_dwc3_depcmd(dev, UDC_DWC3_DEPCMD(ep_data->epn), flags, NULL);
	if (ret != 0) {
		LOG_ERR("Failed to clear stall for endpoint 0x%02x: %d",
			ep_data->cfg.addr, ret);
		return ret;
	}

	LOG_DBG("DepClearStall done ep=0x%02x", ep_data->cfg.addr);
	return 0;
}

static int udc_dwc3_depcmd_start_xfer(const struct device *const dev,
				      struct udc_dwc3_ep_data *const ep_data)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	uint32_t reg;
	int ret;

	/* Make sure the device is in U0 state, assuming TX FIFO is empty */
	reg = sys_read32(base + UDC_DWC3_DCTL);
	reg &= ~UDC_DWC3_DCTL_ULSTCHNGREQ_MASK;
	reg |= UDC_DWC3_DCTL_ULSTCHNGREQ_REMOTEWAKEUP;
	sys_write32(reg, base + UDC_DWC3_DCTL);

	sys_write32(HI32((uintptr_t)ep_data->trb_buf), base + UDC_DWC3_DEPCMDPAR0(ep_data->epn));
	sys_write32(LO32((uintptr_t)ep_data->trb_buf), base + UDC_DWC3_DEPCMDPAR1(ep_data->epn));

	ret = udc_dwc3_depcmd(dev, UDC_DWC3_DEPCMD(ep_data->epn),
			      UDC_DWC3_DEPCMD_DEPSTRTXFER, &ep_data->xferrscidx);
	if (ret < 0) {
		LOG_ERR("Failed to start transfer for endpoint 0x%02x: %d",
			ep_data->cfg.addr, ret);
		return ret;
	}

	LOG_DBG("DepStartXfer done ep=0x%02x xferrscidx=0x%x",
		ep_data->cfg.addr, ep_data->xferrscidx);
	return 0;
}

static int udc_dwc3_depcmd_update_xfer(const struct device *const dev,
					struct udc_dwc3_ep_data *const ep_data)
{
	uint32_t flags = 0;
	int ret;

	flags |= UDC_DWC3_DEPCMD_DEPUPDXFER;
	flags |= FIELD_PREP(UDC_DWC3_DEPCMD_XFERRSCIDX_MASK, ep_data->xferrscidx);

	ret = udc_dwc3_depcmd(dev, UDC_DWC3_DEPCMD(ep_data->epn), flags, NULL);
	if (ret != 0) {
		LOG_ERR("Failed to update transfer for endpoint 0x%02x: %d",
			ep_data->cfg.addr, ret);
		return ret;
	}

	LOG_INF("DepUpdateXfer done ep 0x%02x, addr 0x%08x, flags 0x%08x, xferrscidx 0x%x",
		ep_data->cfg.addr, UDC_DWC3_DEPCMD(ep_data->epn), flags, ep_data->xferrscidx);
	return 0;
}

static int udc_dwc3_depcmd_end_xfer(const struct device *const dev,
				    struct udc_dwc3_ep_data *const ep_data,
				    uint32_t flags)
{
	int ret;

	flags |= FIELD_PREP(UDC_DWC3_DEPCMD_XFERRSCIDX_MASK, ep_data->xferrscidx);
	flags |= UDC_DWC3_DEPCMD_DEPENDXFER;

	ret = udc_dwc3_depcmd(dev, UDC_DWC3_DEPCMD(ep_data->epn), flags, NULL);
	if (ret != 0) {
		LOG_ERR("Failed to end transfer for endpoint 0x%02x: %d",
			ep_data->cfg.addr, ret);
		return ret;
	}

	/* for cores versions less than 3.10a */
	k_msleep(1);

	LOG_DBG("DepEndXfer done ep=0x%02x", ep_data->cfg.addr);
	return 0;
}

static int udc_dwc3_depcmd_start_config(const struct device *const dev,
					 bool is_control)
{
	uint32_t flags = 0;
	int ret;

	flags |= FIELD_PREP(UDC_DWC3_DEPCMD_XFERRSCIDX_MASK, is_control ? 0 : 2);
	flags |= UDC_DWC3_DEPCMD_DEPSTARTCFG;

	ret = udc_dwc3_depcmd(dev, UDC_DWC3_DEPCMD(0), flags, NULL);
	if (ret != 0) {
		LOG_ERR("Failed to start configuration for %scontrol endpoint: %d",
			is_control ? "control" : "non-control", ret);
		return ret;
	}

	LOG_DBG("DepStartConfig done ep=%s", is_control ? "control" : "non-control");
	return 0;
}

/*
 * Transfer Requests (TRB)
 *
 * DWC3 receives transfer requests from this driver through a shared memory
 * buffer, resubmitted upon every new transfer (through either Start or
 * Update command).
 */

static void dwc3_cache_flush_trb_buf(struct udc_dwc3_ep_data *const ep_data)
{
	if (IS_ENABLED(CONFIG_DCACHE)) {
		sys_cache_data_flush_range(
			ep_data->trb_buf,
			sizeof(*ep_data->trb_buf) * CONFIG_UDC_DWC3_TRB_NUM);
	}
}

static void dwc3_cache_invd_trb_buf(struct udc_dwc3_ep_data *const ep_data)
{
	if (IS_ENABLED(CONFIG_DCACHE)) {
		sys_cache_data_invd_range(
			ep_data->trb_buf,
			sizeof(*ep_data->trb_buf) * CONFIG_UDC_DWC3_TRB_NUM);
	}
}

static void dwc3_cache_invd_net_buf(struct net_buf *buf)
{
	if (IS_ENABLED(CONFIG_DCACHE)) {
		sys_cache_data_invd_range(buf->data, buf->size);
	}
}

static void dwc3_cache_flush_net_buf(struct net_buf *buf)
{
	if (IS_ENABLED(CONFIG_DCACHE)) {
		sys_cache_data_flush_range(buf->data, buf->len);
	}
}

/* Submit both a buffer to the "active" FIFO and data pointers to the TRB ring buffer. */
static int udc_dwc3_push_trb(struct udc_dwc3_ep_data *const ep_data,
				     struct net_buf *const buf, const uint32_t ctrl)
{
	volatile struct udc_dwc3_trb *const trb = &ep_data->trb_buf[ep_data->head];

	/* If the next TRB in the chain is still owned by the hardware, need
	 * to retry later when more resources become available.
	 */
	if (ep_data->full) {
		LOG_ERR("Pushing to TRB ring buffer while it is full");
		return -ENOBUFS;
	}

	/* TRB# with one more chunk of data */
	trb->addr_lo = LO32((uintptr_t)buf->data);
	trb->addr_hi = HI32((uintptr_t)buf->data);
	trb->status = USB_EP_DIR_IS_IN(ep_data->cfg.addr) ? buf->len : buf->size;
	dwc3_cache_flush_trb_buf(ep_data);

	/* Write HWO=1 last in case TRBs are fetched ahead of time by DWC3 */
	trb->ctrl = ctrl;
	dwc3_cache_flush_trb_buf(ep_data);

	LOG_DBG("PUSH %u, buf %p, data %p, size %u",
		ep_data->head, (void *)buf, (void *)buf->data, buf->size);

	/* -1 for link trb */
	ep_data->head = (ep_data->head + 1) % (CONFIG_UDC_DWC3_TRB_NUM - 1);

	/* If the head touches the tail after we add something, we are full */
	ep_data->full = (ep_data->head == ep_data->tail);

	k_fifo_put(&ep_data->active, buf);

	return 0;
}

/* Extract a TRB from the TRB ring buffer and its matching buffer from the endpoint FIFO */
static int udc_dwc3_pop_trb(struct udc_dwc3_ep_data *const ep_data, struct net_buf **buf,
				   struct udc_dwc3_trb *trb)
{
	if (!ep_data->full && ep_data->head == ep_data->tail) {
		/* Ring empty */
		return -ENOENT;
	}

	dwc3_cache_invd_trb_buf(ep_data);
	*trb = ep_data->trb_buf[ep_data->tail];

	if ((trb->ctrl & UDC_DWC3_TRB_CTRL_HWO) != 0) {
		return -EBUSY;
	}

	*buf = k_fifo_get(&ep_data->active, K_NO_WAIT);
	if (*buf == NULL) {
		LOG_ERR("Missing buffer for TRB %d, ep 0x%02X", ep_data->tail, ep_data->cfg.addr);
		return -ENOBUFS;
	}

	LOG_DBG("POP %u EP 0x%02x, buf %p, data %p",
		ep_data->tail, ep_data->cfg.addr, (void *)*buf, (void *)(*buf)->data);

	/* -1 for link trb */
	ep_data->tail = (ep_data->tail + 1) % (CONFIG_UDC_DWC3_TRB_NUM - 1);

	/* If we just pulled a TRB, we know we made one hole and we are not full anymore */
	ep_data->full = false;

	/* For buffers coming from the host, update the size actually received */
	if (USB_EP_DIR_IS_OUT(ep_data->cfg.addr)) {
		net_buf_add(*buf,
			(*buf)->size - FIELD_GET(UDC_DWC3_TRB_STATUS_BUFSIZ_MASK, trb->status));
		dwc3_cache_invd_net_buf(*buf);
	}

	return 0;
}

static void udc_dwc3_ring_reset(struct udc_dwc3_ep_data *const ep_data)
{
	ep_data->head = ep_data->tail = 0;
	ep_data->full = false;
}

static int udc_dwc3_trb_nonctrl_init(const struct device *const dev,
				   struct udc_dwc3_ep_data *const ep_data)
{
	volatile struct udc_dwc3_trb *trb = ep_data->trb_buf;
	const uint32_t i = CONFIG_UDC_DWC3_TRB_NUM - 1;

	LOG_DBG("Initializing normal TRB");

	/* HWO=0 on the first TRB will prevent the transfers to start until configured */
	memset((void *)trb, 0x00, sizeof(*trb) * CONFIG_UDC_DWC3_TRB_NUM);

	/* TRB LINK that loops the ring buffer back to the beginning */
	trb[i].addr_lo = LO32((uintptr_t)ep_data->trb_buf);
	trb[i].addr_hi = HI32((uintptr_t)ep_data->trb_buf);
	trb[i].ctrl = UDC_DWC3_TRB_CTRL_TRBCTL_LINK_TRB | UDC_DWC3_TRB_CTRL_HWO;
	dwc3_cache_flush_trb_buf(ep_data);

	/* Start the transfer during initialization, update it continuously at runtime */
	return udc_dwc3_depcmd_start_xfer(dev, ep_data);
}

static int udc_dwc3_trb_ctrl_out(const struct device *const dev, struct net_buf *const buf,
				  const uint32_t ctrl)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	struct udc_dwc3_ep_data *const ep_data = &cfg->ep_data[0];
	volatile struct udc_dwc3_trb *const trb = ep_data->trb_buf;

	trb[0].addr_lo = LO32((uintptr_t)buf->data);
	trb[0].addr_hi = HI32((uintptr_t)buf->data);
	trb[0].status = buf->size;
	dwc3_cache_flush_trb_buf(ep_data);

	trb[0].ctrl = ctrl | UDC_DWC3_TRB_CTRL_LST | UDC_DWC3_TRB_CTRL_HWO;
	dwc3_cache_flush_trb_buf(ep_data);

	return udc_dwc3_depcmd_start_xfer(dev, ep_data);
}

static int udc_dwc3_trb_ctrl_in(const struct device *const dev,
				struct net_buf *const buf,
				const uint32_t ctrl)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	struct udc_dwc3_ep_data *const ep_data = &cfg->ep_data[1];
	volatile struct udc_dwc3_trb *const trb = ep_data->trb_buf;

	if (udc_ep_buf_has_zlp(buf)) {
		trb[0].addr_lo = LO32((uintptr_t)buf->data);
		trb[0].addr_hi = HI32((uintptr_t)buf->data);
		trb[0].status = buf->len;
		dwc3_cache_flush_trb_buf(ep_data);

		trb[0].ctrl = ctrl | UDC_DWC3_TRB_CTRL_CHN | UDC_DWC3_TRB_CTRL_HWO;
		dwc3_cache_flush_trb_buf(ep_data);

		trb[1].addr_lo = 0;
		trb[1].addr_hi = 0;
		trb[1].status = 0;
		dwc3_cache_flush_trb_buf(ep_data);

		trb[1].ctrl = ctrl | UDC_DWC3_TRB_CTRL_LST | UDC_DWC3_TRB_CTRL_HWO;
		dwc3_cache_flush_trb_buf(ep_data);
	} else {
		trb[0].addr_lo = LO32((uintptr_t)buf->data);
		trb[0].addr_hi = HI32((uintptr_t)buf->data);
		trb[0].status = buf->len;
		dwc3_cache_flush_trb_buf(ep_data);

		trb[0].ctrl = ctrl | UDC_DWC3_TRB_CTRL_LST | UDC_DWC3_TRB_CTRL_HWO;
		dwc3_cache_flush_trb_buf(ep_data);
	}

	return udc_dwc3_depcmd_start_xfer(dev, ep_data);
}

static int udc_dwc3_trb_bulk(const struct device *const dev,
			     struct udc_dwc3_ep_data *const ep_data)
{
	uint32_t ctrl = UDC_DWC3_TRB_CTRL_IOC | UDC_DWC3_TRB_CTRL_HWO | UDC_DWC3_TRB_CTRL_CSP;
	struct udc_dwc3_trb trb = {};
	struct net_buf *buf;
	int ret;

	if (ep_data->full) {
		LOG_DBG("EP 0x%02x: no more room for a buffer", ep_data->cfg.addr);
		return -EBUSY;
	}

	buf = udc_buf_get(&ep_data->cfg);
	if (buf == NULL) {
		LOG_DBG("EP 0x%02x: every buffer armed", ep_data->cfg.addr);
		return -ENODATA;
	}

	LOG_INF("TRB_BULK_EP_0x%02x, buf %p, data %p, size %u, len %u",
		ep_data->cfg.addr, (void *)buf, (void *)buf->data, buf->size, buf->len);

	if (udc_ep_buf_has_zlp(buf)) {
		LOG_INF("Buffer has a ZLP flag");
		ctrl |= UDC_DWC3_TRB_CTRL_TRBCTL_NORMAL_ZLP;
	} else {
		ctrl |= UDC_DWC3_TRB_CTRL_TRBCTL_NORMAL;
	}

	ret = udc_dwc3_push_trb(ep_data, buf, ctrl);
	if (ret != 0) {
		return ret;
	}

	ret = udc_dwc3_depcmd_update_xfer(dev, ep_data);
	if (ret != 0) {
		goto error;
	}

	udc_ep_set_busy(&ep_data->cfg, true);

	return 0;

error:
	if (udc_dwc3_pop_trb(ep_data, &buf, &trb) == 0) {
		udc_submit_ep_event(dev, buf, -EINVAL);
	}
	return ret;
}

/*
 * Control buffers
 *
 * There is a dedicated worker for control buffers, called whenever there is an opportunity to send
 * more, and only when all conditions are met.
 *
 * DWC3 internal control buffer state machine does not support them being submitted out of order.
 * This means the driver has to wait the XferNotReady event from the host to make sure the order
 * is respected. This trusts the host for sending the requests in correct order.
 *
 * The USB stack will submit the control buffers out of order, which is supported by most USB
 * controllers (i.e. IN and OUT submitted at the same time rather than one after another).
 *
 *  The TRBs are effectively submitted when the following conditions are met:
 *
 * - There is a buffer ready for ths endopint.
 * - There is an XferNotReady event submitted.
 * - The other endpoint is not busy anymore
 */

static int udc_dwc3_ctrl_next_in(const struct device *const dev,
				 struct net_buf *const buf)
{
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	const struct udc_buf_info bi = *udc_get_buf_info(buf);
	int ret;

	if ((priv->expected_ctrl_type == UDC_DWC3_CTRL_DATA_IN) != bi.data ||
	    (priv->expected_ctrl_type == UDC_DWC3_CTRL_STATUS_IN) != bi.status) {
		LOG_ERR("Expecting a different buffer type given the last XferNotReady message");
		return -EINVAL;
	}

	if (bi.data) {
		LOG_DBG("TRB_CONTROL_IN_DATA len %d, data %p", buf->len, (void *)buf->data);
		ret = udc_dwc3_trb_ctrl_in(dev, buf, UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_DATA);
	} else if (bi.status && priv->last_setup.wLength == 0) {
		buf->size = 0;
		LOG_DBG("TRB_CONTROL_IN_STATUS_2 len %d, data %p", buf->len, (void *)buf->data);
		ret = udc_dwc3_trb_ctrl_in(dev, buf, UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_STATUS_2);
	} else if (bi.status) {
		buf->size = 0;
		LOG_DBG("TRB_CONTROL_IN_STATUS_3 len %d, data %p", buf->len, (void *)buf->data);
		ret = udc_dwc3_trb_ctrl_in(dev, buf, UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_STATUS_3);
	} else {
		LOG_ERR("Unknown buffer IN type");
		udc_submit_ep_event(dev, buf, -EINVAL);
		ret = -EINVAL;
	}

	priv->expected_ctrl_type = 0;

	return ret;
}

static int udc_dwc3_ctrl_next_out(const struct device *const dev,
				  struct net_buf *const buf)
{
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	const struct udc_buf_info bi = *udc_get_buf_info(buf);
	int ret;

	if ((priv->expected_ctrl_type == UDC_DWC3_CTRL_SETUP) != bi.setup ||
	    (priv->expected_ctrl_type == UDC_DWC3_CTRL_DATA_OUT) != bi.data ||
	    (priv->expected_ctrl_type == UDC_DWC3_CTRL_STATUS_OUT) != bi.status) {
		LOG_ERR("Expecting a different buffer type given the last XferNotReady message");
		return -EINVAL;
	}

	if (bi.setup) {
		LOG_DBG("TRB_CONTROL_OUT_SETUP size %d, data %p", buf->size, (void *)buf->data);
		ret = udc_dwc3_trb_ctrl_out(dev, buf, UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_SETUP);
	} else if (bi.data) {
		LOG_DBG("TRB_CONTROL_OUT_DATA size %d, data %p", buf->size, (void *)buf->data);
		ret = udc_dwc3_trb_ctrl_out(dev, buf, UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_DATA);
	} else if (bi.status) {
		buf->size = 0;
		LOG_DBG("TRB_CONTROL_OUT_STATUS_3 size %d, data %p", buf->size, (void *)buf->data);
		ret = udc_dwc3_trb_ctrl_out(dev, buf, UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_STATUS_3);
	} else {
		LOG_ERR("Unknown buffer OUT, size %d, data %p", buf->size, (void *)buf->data);
		udc_submit_ep_event(dev, buf, -EINVAL);
		ret = -EINVAL;
	}

	priv->expected_ctrl_type = 0;

	return ret;
}

static int udc_dwc3_ctrl_try(const struct device *const dev,
			     struct udc_dwc3_ep_data *ep_data)
{
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	struct net_buf *buf;
	struct udc_buf_info *bi;
	int ret;

	buf = udc_buf_peek(&ep_data->cfg);
	if (buf == NULL) {
		LOG_INF("No buffer for ep 0x%02X yet", ep_data->cfg.addr);
		return 0;
	}

	bi = udc_get_buf_info(buf);

	if ((priv->expected_ctrl_type == UDC_DWC3_CTRL_SETUP && !bi->setup) ||
	    (priv->expected_ctrl_type == UDC_DWC3_CTRL_DATA_IN && !bi->data) ||
	    (priv->expected_ctrl_type == UDC_DWC3_CTRL_DATA_OUT && !bi->data) ||
	    (priv->expected_ctrl_type == UDC_DWC3_CTRL_STATUS_IN && !bi->status) ||
	    (priv->expected_ctrl_type == UDC_DWC3_CTRL_STATUS_OUT && !bi->status)) {
		LOG_INF("Head buffer of ep 0x%02X does not match stage %d (%u:%u:%u)",
			ep_data->cfg.addr, priv->expected_ctrl_type,
			bi->setup, bi->data, bi->status);
		return -EBADMSG;
	}

	if (USB_EP_DIR_IS_IN(ep_data->cfg.addr)) {
		ret = udc_dwc3_ctrl_next_in(dev, buf);
	} else {
		ret = udc_dwc3_ctrl_next_out(dev, buf);
	}
	if (ret != 0) {
		return ret;
	}

	udc_ep_set_busy(&ep_data->cfg, true);

	return 0;
}

static void udc_dwc3_ctrl_worker(struct k_work *work)
{
	struct udc_dwc3_ep_data *const ep_data = CONTAINER_OF(work, struct udc_dwc3_ep_data, work);
	const struct device *const dev = ep_data->dev;
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	const struct udc_dwc3_config *const cfg = dev->config;
	int ret = 0;

	udc_lock_internal(dev, K_FOREVER);

	if (udc_ep_is_busy(&cfg->ep_data[1].cfg) ||
	    udc_ep_is_busy(&cfg->ep_data[0].cfg)) {
		LOG_INF("Control endpoints still busy, not loading next buffer");
		goto end;
	}

	LOG_DBG("Working on control endpoints, none busy");

	if (priv->expected_ctrl_type == UDC_DWC3_CTRL_DATA_IN ||
	    priv->expected_ctrl_type == UDC_DWC3_CTRL_STATUS_IN) {
		ret = udc_dwc3_ctrl_try(dev, &cfg->ep_data[1]);
	}

	if (priv->expected_ctrl_type == UDC_DWC3_CTRL_SETUP ||
	    priv->expected_ctrl_type == UDC_DWC3_CTRL_DATA_OUT ||
	    priv->expected_ctrl_type == UDC_DWC3_CTRL_STATUS_OUT) {
		ret = udc_dwc3_ctrl_try(dev, &cfg->ep_data[0]);
	}
end:
	udc_unlock_internal(dev);

	if (ret != 0) {
		LOG_WRN("Returning an error for control endpoints to the stack: %d", ret);
		udc_submit_event(dev, UDC_EVT_ERROR, ret);
	}
}

/*
 * Events
 *
 * Process the events from the event ring buffer. Interrupts gives us a
 * hint that an event is available, which we fetch from a ring buffer shared
 * with the hardware.
 */

static int udc_dwc3_on_soft_reset(const struct device *const dev)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	k_timepoint_t timepoint;
	uint32_t reg;

	/* Read the chip identification */
	reg = sys_read32(base + UDC_DWC3_GCOREID);
	LOG_INF("event: coreid=0x%04lx rel=0x%04lx",
		FIELD_GET(UDC_DWC3_GCOREID_CORE_MASK, reg),
		FIELD_GET(UDC_DWC3_GCOREID_REL_MASK, reg));
	if (FIELD_GET(UDC_DWC3_GCOREID_CORE_MASK, reg) != UDC_DWC3_GCOREID_CORE_VALUE) {
		LOG_ERR("Unexpected core ID");
		return -EIO;
	}

	/* Configure DWC3 to device mode */
	reg = sys_read32(base + UDC_DWC3_GCTL);
	reg &= ~UDC_DWC3_GCTL_PRTCAPDIR_MASK;
	reg |= UDC_DWC3_GCTL_PRTCAPDIR_DEVICE;
	sys_write32(reg, base + UDC_DWC3_GCTL);

	/* Reset the Device Controller */
	timepoint = sys_timepoint_calc(SOFT_RESET_TIMEOUT);
	reg = UDC_DWC3_DCTL_CSFTRST;
	reg |= FIELD_PREP(UDC_DWC3_DCTL_LPM_NYET_THRES_MASK, 15);
	sys_write32(reg, base + UDC_DWC3_DCTL);
	while ((sys_read32(base + UDC_DWC3_DCTL) & UDC_DWC3_DCTL_CSFTRST) != 0) {
		if (sys_timepoint_expired(timepoint)) {
			LOG_ERR("Soft reset timed out");
			return -ETIMEDOUT;
		}
	}
	k_sleep(K_USEC(100));

	/* AXI access: minimum sane defaults as advised by the datasheet */
	reg = sys_read32(base + UDC_DWC3_GSBUSCFG0);
	reg |= UDC_DWC3_GSBUSCFG0_INCR4BRSTENA;
	reg |= UDC_DWC3_GSBUSCFG0_INCRBRSTENA;
	sys_write32(reg, base + UDC_DWC3_GSBUSCFG0);

	/* Configure the event buffer, now that AXI access is setup */
	memset((void *)cfg->evt_buf, 0, CONFIG_UDC_DWC3_EVENTS_NUM * sizeof(uint32_t));
	if (IS_ENABLED(CONFIG_DCACHE)) {
		sys_cache_data_flush_range(
			(void *)cfg->evt_buf, CONFIG_UDC_DWC3_EVENTS_NUM * sizeof(uint32_t));
	}
	sys_write32(HI32((uintptr_t)cfg->evt_buf), base + UDC_DWC3_GEVNTADR_HI(0));
	sys_write32(LO32((uintptr_t)cfg->evt_buf), base + UDC_DWC3_GEVNTADR_LO(0));
	reg = (uint32_t)(CONFIG_UDC_DWC3_EVENTS_NUM * sizeof(uint32_t));
	sys_write32(reg, base + UDC_DWC3_GEVNTSIZ(0));
	LOG_INF("Enabling events, buffer size is %u bytes", reg);
	sys_write32(0, base + UDC_DWC3_GEVNTCOUNT(0));
	/* Make sure the event buffer config propagated before risking generating events */
	k_sleep(K_USEC(100));

	/* Letting GTXTHRCFG and GRXTHRCFG unchanged */
	/* Letting GUID unchanged */
	/* Letting GUSB3PIPECTL unchanged */

	reg = sys_read32(base + UDC_DWC3_GUSB2PHYCFG);
	if (cfg->usb2_phy_type == UDC_DWC3_USB2_PHY_TYPE_UTMI) {
		reg &= ~UDC_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK;
		reg |= UDC_DWC3_GUSB2PHYCFG_USBTRDTIM_8BIT;
		reg |= UDC_DWC3_GUSB2PHYCFG_PHYIF;
	}
	if (cfg->usb2_phy_type == UDC_DWC3_USB2_PHY_TYPE_UTMI_WIDE) {
		reg &= ~UDC_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK;
		reg |= UDC_DWC3_GUSB2PHYCFG_USBTRDTIM_16BIT;
		reg |= UDC_DWC3_GUSB2PHYCFG_PHYIF;
	}
	sys_write32(reg, base + UDC_DWC3_GUSB2PHYCFG);

	reg = sys_read32(base + UDC_DWC3_GUCTL2);
	reg |= UDC_DWC3_GUCTL2_RST_ACTBITLATER;
	sys_write32(reg, base + UDC_DWC3_GUCTL2);

	/* Set the USB device configuration, including max supported speed */
	sys_write32(UDC_DWC3_DCFG_PERFRINT_90, base + UDC_DWC3_DCFG);
	if (IS_ENABLED(CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED)) {
		LOG_DBG("UDC_DWC3_SPEED_IDX_HIGH_SPEED");
		sys_set_bits(base + UDC_DWC3_DCFG, UDC_DWC3_DCFG_DEVSPD_HIGH_SPEED);
	} else {
		LOG_DBG("UDC_DWC3_SPEED_IDX_FULL_SPEED");
		sys_set_bits(base + UDC_DWC3_DCFG, UDC_DWC3_DCFG_DEVSPD_FULL_SPEED);
	}

	/* Set the number of USB3 packets the device can receive at once */
	reg = sys_read32(base + UDC_DWC3_DCFG);
	reg &= ~UDC_DWC3_DCFG_NUMP_MASK;
	reg |= FIELD_PREP(UDC_DWC3_DCFG_NUMP_MASK, 15);
	sys_write32(reg, base + UDC_DWC3_DCFG);

	/* Enable reception of all USB events except UDC_DWC3_DEVTEN_ULSTCNGEN */
	reg = UDC_DWC3_DEVTEN_INACTTIMEOUTRCVEDEN;
	reg |= UDC_DWC3_DEVTEN_VNDRDEVTSTRCVEDEN;
	reg |= UDC_DWC3_DEVTEN_EVNTOVERFLOWEN;
	reg |= UDC_DWC3_DEVTEN_CMDCMPLTEN;
	reg |= UDC_DWC3_DEVTEN_ERRTICERREN;
	reg |= UDC_DWC3_DEVTEN_HIBERNATIONREQEVTEN;
	reg |= UDC_DWC3_DEVTEN_WKUPEVTEN;
	reg |= UDC_DWC3_DEVTEN_CONNECTDONEEN;
	reg |= UDC_DWC3_DEVTEN_USBRSTEN;
	reg |= UDC_DWC3_DEVTEN_DISCONNEVTEN;
	sys_write32(reg, base + UDC_DWC3_DEVTEN);

	/* Configure control endpoints */
	return udc_dwc3_depcmd_start_config(dev, true);
}

static int udc_dwc3_on_usb_reset(const struct device *const dev)
{
	LOG_DBG("Going through DWC3 reset logic");

	/* TODO: wait that all transfers did complete (if needed) */
	return 0;
}

static int udc_dwc3_on_connect_done(const struct device *const dev)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	uint16_t mps = 0;
	uint32_t reg;
	int ret;

	/* Adjust parameters against the connection speed */
	reg = sys_read32(base + UDC_DWC3_DSTS);

	if ((reg & UDC_DWC3_DSTS_CONNECTSPD_MASK) == UDC_DWC3_DSTS_CONNECTSPD_FS ||
	    (reg & UDC_DWC3_DSTS_CONNECTSPD_MASK) == UDC_DWC3_DSTS_CONNECTSPD_HS) {
		mps = 64;
	} else {
		LOG_ERR("Unsupported connection speed %lu",
			(reg & UDC_DWC3_DSTS_CONNECTSPD_MASK));
		return -ENOTSUP;
	}

	/* Reconfigure control endpoints connection speed */
	udc_get_ep_cfg(dev, USB_CONTROL_EP_OUT)->mps = mps;
	udc_get_ep_cfg(dev, USB_CONTROL_EP_IN)->mps = mps;

	ret = udc_dwc3_depcmd_ep_config(dev, &cfg->ep_data[1]);
	if (ret != 0) {
		return ret;
	}

	ret = udc_dwc3_depcmd_ep_config(dev, &cfg->ep_data[0]);
	if (ret != 0) {
		return ret;
	}

	/* Letting GTXFIFOSIZn unchanged */

	/* After successful speed negotiation, DWC3 sends a CONNECT_DONE event.
	 * Then only the speed-related registers are populated, and we can
	 * report the "reset" event (instead of during USB_RESET).
	 */
	udc_submit_event(dev, UDC_EVT_RESET, 0);

	return 0;
}

/*
 * Handle completion of a CONTROL IN packet (device -> host).
 *
 * Further characterize which type of CONTROL IN packet that is.
 * Handle actions common to all CONTROL IN packets.
 */
static int udc_dwc3_on_ctrl_in(const struct device *const dev)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	struct udc_dwc3_ep_data *const ep_data = &cfg->ep_data[1];
	const uint32_t trb_trbctl = ep_data->trb_buf[0].ctrl & UDC_DWC3_TRB_CTRL_TRBCTL_MASK;
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	struct net_buf *buf;
	struct udc_buf_info bi;

	buf = udc_buf_get(&ep_data->cfg);
	if (buf == NULL) {
		LOG_ERR("Missing buffer submitted for ep 0x%02X", ep_data->cfg.addr);
		return -ENOBUFS;
	}

	bi = *udc_get_buf_info(buf);

	LOG_DBG("%u:%u:%u", bi.setup, bi.data, bi.status);

	if (trb_trbctl == UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_STATUS_2 ||
	    trb_trbctl == UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_STATUS_3) {
		LOG_HEXDUMP_DBG(buf->data, buf->len, "CTRL STATUS packet sent");
		net_buf_reset(buf);
		priv->expected_ctrl_type = UDC_DWC3_CTRL_SETUP;
	} else if (trb_trbctl == UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_DATA) {
		LOG_DBG("CTRL DATA packet %p", (void *)buf->data);
		LOG_HEXDUMP_DBG(buf->data, buf->len, "CTRL DATA packet sent");
	} else {
		LOG_ERR("Unexpected IN packet type: 0x%x", trb_trbctl);
		return -EBADMSG;
	}

	memset(&ep_data->trb_buf[0], 0x00, sizeof(ep_data->trb_buf[0]));
	dwc3_cache_flush_trb_buf(ep_data);

	udc_submit_ep_event(dev, buf, 0);

	/* Used when receiving a completed buffer from the hardware: mark as free */
	udc_ep_set_busy(&ep_data->cfg, false);

	k_work_submit_to_queue(udc_get_work_q(), &ep_data->work);

	return 0;
}

/*
 * Handle completion of a CONTROL OUT packet (host -> device).
 *
 * Further characterize which type of CONTROL OUT packet that is.
 * Handle actions common to all CONTROL OUT packets.
 */
static int udc_dwc3_on_ctrl_out(const struct device *const dev)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	struct udc_dwc3_ep_data *const ep_data = &cfg->ep_data[0];
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	struct net_buf *buf;
	uint32_t trb_trbctl;
	uint32_t trb_status;
	uint32_t trb_bufsiz;
	int ret = 0;

	dwc3_cache_invd_trb_buf(ep_data);
	trb_trbctl = ep_data->trb_buf[0].ctrl & UDC_DWC3_TRB_CTRL_TRBCTL_MASK;
	trb_status = ep_data->trb_buf[0].status;
	trb_bufsiz = FIELD_GET(UDC_DWC3_TRB_STATUS_BUFSIZ_MASK, trb_status);

	if (trb_trbctl == UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_SETUP) {
		struct usb_setup_packet *setup_packet;

		buf = udc_buf_peek(&ep_data->cfg);
		if (buf == NULL) {
			LOG_ERR("Missing buffer for ep 0x%02X", ep_data->cfg.addr);
			return -ENOBUFS;
		}

		dwc3_cache_invd_net_buf(buf);
		setup_packet = (void *)buf->data;

		if (buf->size < sizeof(*setup_packet)) {
			LOG_ERR("Invalid size for setup packet buffer: %u", buf->size);
			buf = udc_buf_get(&ep_data->cfg);
			ret = -ENOBUFS;
			goto error;
		}

		/* A new request starts: forget XferNotReady events of the previous one */
		priv->expected_ctrl_type = 0;

		LOG_HEXDUMP_DBG(setup_packet, sizeof(*setup_packet), "Submitting SETUP");
		priv->last_setup = *setup_packet;
		udc_setup_received(dev, setup_packet);
	} else {
		buf = udc_buf_get(&ep_data->cfg);
		if (buf == NULL) {
			LOG_ERR("Missing buffer for ep 0x%02X", ep_data->cfg.addr);
			ret = -ENOBUFS;
			goto error;
		}

		/* Update the size to what the hardware reports */
		net_buf_add(buf, buf->size - trb_bufsiz);
		dwc3_cache_invd_net_buf(buf);

		if (trb_trbctl == UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_DATA) {
			LOG_HEXDUMP_DBG(buf->data, buf->len, "CTRL DATA received");
		} else if (trb_trbctl == UDC_DWC3_TRB_CTRL_TRBCTL_CONTROL_STATUS_3) {
			LOG_DBG("CTRL STATUS received");
			net_buf_reset(buf);

			/* not XferNotReady event that could set it: set it ahead of time */
			priv->expected_ctrl_type = UDC_DWC3_CTRL_SETUP;
		} else {
			LOG_ERR("Unexpected OUT packet type: 0x%x", trb_trbctl);
			ret = -EINVAL;
			goto error;
		}

		udc_submit_ep_event(dev, buf, 0);
	}

	memset(&ep_data->trb_buf[0], 0x00, sizeof(ep_data->trb_buf[0]));
	dwc3_cache_flush_trb_buf(ep_data);

	k_work_submit_to_queue(udc_get_work_q(), &ep_data->work);

	udc_ep_set_busy(&ep_data->cfg, false);
	return 0;

error:
	if (buf == NULL) {
		udc_submit_event(dev, UDC_EVT_ERROR, ret);
	} else {
		udc_submit_ep_event(dev, buf, ret);
	}
	udc_ep_set_busy(&ep_data->cfg, false);
	return ret;
}

static int udc_dwc3_on_xfer_not_ready_in(const struct device *const dev, const uint32_t evt)
{
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	const struct udc_dwc3_config *const cfg = dev->config;

	/* When setup is expected, skip all other types until it is received */
	if (priv->expected_ctrl_type == UDC_DWC3_CTRL_SETUP) {
		return 0;
	}

	/* The stage's TRB is in the controller already: nothing to arm. */
	if ((evt & UDC_DWC3_DEPEVT_STATUS_TRANSFER_ACTIVE) != 0) {
		LOG_DBG("CTRL TRB IN already active, waiting completion");
		return 0;
	}

	switch (evt & UDC_DWC3_DEPEVT_STATUS_CONTROL_MASK) {
	default:
	case UDC_DWC3_DEPEVT_STATUS_CONTROL_SETUP:
		LOG_ERR("Invalid event (SETUP IN not possible)");
		break;
	case UDC_DWC3_DEPEVT_STATUS_CONTROL_DATA:
		LOG_DBG("UDC_DWC3_DEPEVT_STATUS_CONTROL_DATA (IN)");
		priv->expected_ctrl_type = UDC_DWC3_CTRL_DATA_IN;
		break;
	case UDC_DWC3_DEPEVT_STATUS_CONTROL_STATUS:
		LOG_DBG("UDC_DWC3_DEPEVT_STATUS_CONTROL_STATUS (IN)");
		priv->expected_ctrl_type = UDC_DWC3_CTRL_STATUS_IN;
		break;
	}

	k_work_submit_to_queue(udc_get_work_q(), &cfg->ep_data[0].work);

	return 0;
}

static int udc_dwc3_on_xfer_not_ready_out(const struct device *const dev, const uint32_t evt)
{
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	const struct udc_dwc3_config *const cfg = dev->config;

	/* When setup is expected, skip all other types until it is received */
	if (priv->expected_ctrl_type == UDC_DWC3_CTRL_SETUP) {
		return 0;
	}

	/* The stage's TRB is in the controller already: nothing to arm. */
	if ((evt & UDC_DWC3_DEPEVT_STATUS_TRANSFER_ACTIVE) != 0) {
		LOG_DBG("CTRL TRB OUT already active, waiting completion");
		return 0;
	}

	switch (evt & UDC_DWC3_DEPEVT_STATUS_CONTROL_MASK) {
	default:
	case UDC_DWC3_DEPEVT_STATUS_CONTROL_SETUP:
		LOG_ERR("Invalid event (SETUP OUT not expected to have an event)");
		return -EINVAL;
	case UDC_DWC3_DEPEVT_STATUS_CONTROL_DATA:
		LOG_DBG("UDC_DWC3_DEPEVT_STATUS_CONTROL_DATA (OUT)");
		priv->expected_ctrl_type = UDC_DWC3_CTRL_DATA_OUT;
		break;
	case UDC_DWC3_DEPEVT_STATUS_CONTROL_STATUS:
		LOG_DBG("UDC_DWC3_DEPEVT_STATUS_CONTROL_STATUS (OUT)");
		priv->expected_ctrl_type = UDC_DWC3_CTRL_STATUS_OUT;
		break;
	}

	k_work_submit_to_queue(udc_get_work_q(), &cfg->ep_data[0].work);

	return 0;
}

/* Report the status of trb, a completed TRB as udc_dwc3_pop_trb() copied it. */
static void udc_dwc3_on_xfer_done(const struct udc_dwc3_trb *const trb)
{
	switch (trb->status & UDC_DWC3_TRB_STATUS_TRBSTS_MASK) {
	case UDC_DWC3_TRB_STATUS_TRBSTS_OK:
		break;
	case UDC_DWC3_TRB_STATUS_TRBSTS_MISSEDISOC:
		LOG_ERR("UDC_DWC3_TRB_STATUS_TRBSTS_MISSEDISOC");
		break;
	case UDC_DWC3_TRB_STATUS_TRBSTS_SETUPPENDING:
		LOG_ERR("UDC_DWC3_TRB_STATUS_TRBSTS_SETUPPENDING");
		/* TODO: handle spurious SETUP packet */
		break;
	case UDC_DWC3_TRB_STATUS_TRBSTS_XFERINPROGRESS:
		LOG_ERR("UDC_DWC3_TRB_STATUS_TRBSTS_XFERINPROGRESS");
		break;
	case UDC_DWC3_TRB_STATUS_TRBSTS_ZLPPENDING:
		LOG_ERR("UDC_DWC3_TRB_STATUS_TRBSTS_ZLPPENDING");
		break;
	default:
		LOG_ERR("Invalid TRB type: 0x%08lx",
			(trb->status & UDC_DWC3_TRB_STATUS_TRBSTS_MASK));
		break;
	}
}

static int udc_dwc3_on_xfer_error_nonctrl(const struct device *const dev, const uint32_t evt)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	const int epn = FIELD_GET(UDC_DWC3_DEPEVT_EPN_MASK, evt);
	struct udc_dwc3_ep_data *const ep_data = &cfg->ep_data[epn];
	struct udc_dwc3_trb trb;
	struct net_buf *buf = NULL;
	int ret;

	LOG_ERR("Transfer error on endpoint 0x%02x", ep_data->cfg.addr);

	ret = udc_dwc3_pop_trb(ep_data, &buf, &trb);
	if (ret != 0) {
		udc_submit_event(dev, UDC_EVT_ERROR, ret);
		return ret;
	}

	ret = udc_submit_ep_event(dev, buf, -ECANCELED);
	if (ret != 0) {
		LOG_ERR("Failed to report error event for buf %p", (void *)buf);
		return ret;
	}

	ret = udc_dwc3_ep_disable(dev, &ep_data->cfg);
	if (ret != 0) {
		LOG_ERR("Failed to resume endpoint 0x%02x", ep_data->cfg.addr);
		return ret;
	}

	ret = udc_dwc3_ep_resume(dev, ep_data);
	if (ret != 0) {
		LOG_ERR("Failed to resume endpoint 0x%02x", ep_data->cfg.addr);
		return ret;
	}

	return 0;
}

static int udc_dwc3_on_xfer_done_nonctrl(const struct device *const dev, const uint32_t evt)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	const int epn = FIELD_GET(UDC_DWC3_DEPEVT_EPN_MASK, evt);
	struct udc_dwc3_ep_data *const ep_data = &cfg->ep_data[epn];
	struct net_buf *buf;
	int ret;

	while (true) {
		struct udc_dwc3_trb trb;

		ret = udc_dwc3_pop_trb(ep_data, &buf, &trb);
		if (ret == -ENOENT || ret == -EBUSY) {
			break;
		}
		if (ret != 0) {
			LOG_ERR("Failed to pop a TRB: %d", ret);
			udc_submit_event(dev, UDC_EVT_ERROR, ret);
			return ret;
		}

		LOG_DBG("XFER_DONE_NORM: EP 0x%02x, data %p",
			ep_data->cfg.addr, (void *)buf->data);

		udc_dwc3_on_xfer_done(&trb);
		udc_ep_set_busy(&ep_data->cfg, false);

		ret = udc_submit_ep_event(dev, buf, 0);
		if (ret != 0) {
			LOG_ERR("Failed to submit buffer %p: %d", (void *)buf, ret);
			return ret;
		}
	}

	/* We just made some room for a new buffer, check if something more to enqueue */
	k_work_submit_to_queue(udc_get_work_q(), &ep_data->work);

	return 0;
}

static const char *udc_dwc3_get_devt_ulstchng_name(const uint32_t dsts)
{
	switch (dsts & UDC_DWC3_DSTS_CONNECTSPD_MASK) {
	case UDC_DWC3_DSTS_CONNECTSPD_SS:
		switch (dsts & UDC_DWC3_DSTS_USBLNKST_MASK) {
		case UDC_DWC3_DSTS_USBLNKST_USB3_U0:
			return "DSTS_USBLNKST_USB3_U0";
		case UDC_DWC3_DSTS_USBLNKST_USB3_U1:
			return "DSTS_USBLNKST_USB3_U1";
		case UDC_DWC3_DSTS_USBLNKST_USB3_U2:
			return "DSTS_USBLNKST_USB3_U2";
		case UDC_DWC3_DSTS_USBLNKST_USB3_U3:
			return "DSTS_USBLNKST_USB3_U3";
		case UDC_DWC3_DSTS_USBLNKST_USB3_SS_DIS:
			return "DSTS_USBLNKST_USB3_SS_DIS";
		case UDC_DWC3_DSTS_USBLNKST_USB3_RX_DET:
			return "DSTS_USBLNKST_USB3_RX_DET";
		case UDC_DWC3_DSTS_USBLNKST_USB3_SS_INACT:
			return "DSTS_USBLNKST_USB3_SS_INACT";
		case UDC_DWC3_DSTS_USBLNKST_USB3_POLL:
			return "DSTS_USBLNKST_USB3_POLL";
		case UDC_DWC3_DSTS_USBLNKST_USB3_RECOV:
			return "DSTS_USBLNKST_USB3_RECOV";
		case UDC_DWC3_DSTS_USBLNKST_USB3_HRESET:
			return "DSTS_USBLNKST_USB3_HRESET";
		case UDC_DWC3_DSTS_USBLNKST_USB3_CMPLY:
			return "DSTS_USBLNKST_USB3_CMPLY";
		case UDC_DWC3_DSTS_USBLNKST_USB3_LPBK:
			return "DSTS_USBLNKST_USB3_LPBK";
		case UDC_DWC3_DSTS_USBLNKST_USB3_RESET_RESUME:
			return "DSTS_USBLNKST_USB3_RESET_RESUME";
		default:
			return "unknown USB3 link state event";
		}
		break;
	case UDC_DWC3_DSTS_CONNECTSPD_HS:
	case UDC_DWC3_DSTS_CONNECTSPD_FS:
		switch (dsts & UDC_DWC3_DSTS_USBLNKST_MASK) {
		case UDC_DWC3_DSTS_USBLNKST_USB2_ON_STATE:
			return "DSTS_USBLNKST_USB2_ON_STATE";
		case UDC_DWC3_DSTS_USBLNKST_USB2_SLEEP_STATE:
			return "DSTS_USBLNKST_USB2_SLEEP_STATE";
		case UDC_DWC3_DSTS_USBLNKST_USB2_SUSPEND_STATE:
			return "DSTS_USBLNKST_USB2_SUSPEND_STATE";
		case UDC_DWC3_DSTS_USBLNKST_USB2_DISCONNECTED:
			return "DSTS_USBLNKST_USB2_DISCONNECTED";
		case UDC_DWC3_DSTS_USBLNKST_USB2_EARLY_SUSPEND:
			return "DSTS_USBLNKST_USB2_EARLY_SUSPEND";
		case UDC_DWC3_DSTS_USBLNKST_USB2_RESET:
			return "DSTS_USBLNKST_USB2_RESET";
		case UDC_DWC3_DSTS_USBLNKST_USB2_RESUME:
			return "DSTS_USBLNKST_USB2_RESUME";
		default:
			return "unknown USB2 link state event";
		}
		break;
	default:
		return "DSTS_USBLNKST (unknown)";
	}
}

static const char *udc_dwc3_get_event_name(const uint32_t evt, const uint32_t dsts)
{
	switch (evt & UDC_DWC3_EVT_MASK) {
	case UDC_DWC3_DEPEVT_XFERCOMPLETE(0):
		return "DEPEVT_XFERCOMPLETE(0)";
	case UDC_DWC3_DEPEVT_XFERCOMPLETE(1):
		return "DEPEVT_XFERCOMPLETE(1)";
	case LISTIFY(30, NORMAL_EP, (: case), UDC_DWC3_DEPEVT_XFERCOMPLETE):
		return "DEPEVT_XFERCOMPLETE(n)";
	case LISTIFY(30, NORMAL_EP, (: case), UDC_DWC3_DEPEVT_XFERINPROGRESS):
		return "DEPEVT_XFERINPROGRESS(n)";
	case UDC_DWC3_DEPEVT_XFERNOTREADY(0):
		return "DEPEVT_XFERNOTREADY(0)";
	case UDC_DWC3_DEPEVT_XFERNOTREADY(1):
		return "DEPEVT_XFERNOTREADY(1)";
	case LISTIFY(30, NORMAL_EP, (: case), UDC_DWC3_DEPEVT_XFERNOTREADY):
		return "DEPEVT_XFERNOTREADY(n)";
	case UDC_DWC3_DEVT_DISCONNEVT:
		return "DEVT_DISCONNEVT";
	case UDC_DWC3_DEVT_USBRST:
		return "DEVT_USBRST";
	case UDC_DWC3_DEVT_CONNECTDONE:
		return "DEVT_CONNECTDONE";
	case UDC_DWC3_DEVT_ULSTCHNG:
		return udc_dwc3_get_devt_ulstchng_name(dsts);
	case UDC_DWC3_DEVT_WKUPEVT:
		return "DEVT_WKUPEVT";
	case UDC_DWC3_DEVT_SUSPEND:
		return "DEVT_SUSPEND";
	case UDC_DWC3_DEVT_SOF:
		return "DEVT_SOF";
	case UDC_DWC3_DEVT_CMDCMPLT:
		return "DEVT_CMDCMPLT";
	case UDC_DWC3_DEVT_VNDRDEVTSTRCVED:
		return "DEVT_VNDRDEVTSTRCVED";
	case UDC_DWC3_DEVT_ERRTICERR:
		return "DEVT_ERRTICERR";
	case UDC_DWC3_DEVT_EVNTOVERFLOW:
		return "DEVT_EVNTOVERFLOW";
	case 0:
		return "empty";
	default:
		return "unknown event";
	}
}

static void udc_dwc3_handle_event(const struct device *const dev, const uint32_t evt)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	const uint32_t dsts = sys_read32(base + UDC_DWC3_DSTS);
	int ret = 0;

	LOG_DBG("=== %s ===", udc_dwc3_get_event_name(evt, dsts));

	switch (evt & UDC_DWC3_EVT_MASK) {
	case UDC_DWC3_DEPEVT_XFERCOMPLETE(0):
		ret = udc_dwc3_on_ctrl_out(dev);
		break;
	case UDC_DWC3_DEPEVT_XFERCOMPLETE(1):
		ret = udc_dwc3_on_ctrl_in(dev);
		break;
	case LISTIFY(30, NORMAL_EP, (: case), UDC_DWC3_DEPEVT_XFERCOMPLETE):
		/* Transfers are setup once, and never restarted during normal operation, so
		 * completion events are unexpected, and trigger an error when found triggered.
		 */
		ret = udc_dwc3_on_xfer_error_nonctrl(dev, evt);
		break;
	case LISTIFY(30, NORMAL_EP, (: case), UDC_DWC3_DEPEVT_XFERINPROGRESS):
		/* A persistent transfer gets new TRBs amended instead of being restarted, so
		 * completion events are the XferInProgress events in this scheme.
		 */
		ret = udc_dwc3_on_xfer_done_nonctrl(dev, evt);
		break;
	case UDC_DWC3_DEPEVT_XFERNOTREADY(0):
		ret = udc_dwc3_on_xfer_not_ready_out(dev, evt);
		break;
	case UDC_DWC3_DEPEVT_XFERNOTREADY(1):
		ret = udc_dwc3_on_xfer_not_ready_in(dev, evt);
		break;
	case UDC_DWC3_DEVT_USBRST:
		ret = udc_dwc3_on_usb_reset(dev);
		break;
	case UDC_DWC3_DEVT_CONNECTDONE:
		ret = udc_dwc3_on_connect_done(dev);
		break;
	case LISTIFY(30, NORMAL_EP, (: case), UDC_DWC3_DEPEVT_XFERNOTREADY):
	case UDC_DWC3_DEVT_ULSTCHNG:
	case UDC_DWC3_DEVT_DISCONNEVT:
	case UDC_DWC3_DEVT_WKUPEVT:
	case UDC_DWC3_DEVT_SUSPEND:
	case UDC_DWC3_DEVT_SOF:
	case UDC_DWC3_DEVT_CMDCMPLT:
	case UDC_DWC3_DEVT_VNDRDEVTSTRCVED:
		break;
	case UDC_DWC3_DEVT_EVNTOVERFLOW:
		LOG_ERR("Event overflow");
		udc_submit_event(dev, UDC_EVT_ERROR, -ENOBUFS);
		break;
	case UDC_DWC3_DEVT_ERRTICERR:
		LOG_ERR("Erratic signals on PHY");
		/* TODO: cancellation of all ongoing buffers, disable/deinit/init/enable cycle */
		udc_submit_event(dev, UDC_EVT_ERROR, -EIO);
		break;
	default:
		LOG_ERR("unknown event: 0x%x", evt);
	}

	if (ret != 0) {
		LOG_WRN("Event handling lead to an error: %d", ret);
		udc_submit_event(dev, UDC_EVT_ERROR, ret);
	}

	LOG_DBG("=== done ===");
}

static void udc_dwc3_event_worker(struct k_work *work)
{
	struct udc_dwc3_data *const priv = CONTAINER_OF(work, struct udc_dwc3_data, event_work);
	const struct device *const dev = priv->dev;
	const struct udc_dwc3_config *const cfg = dev->config;
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	uint32_t evt;
	uint32_t reg;

	udc_lock_internal(dev, K_FOREVER);

	while (true) {
		reg = sys_read32(base + UDC_DWC3_GEVNTCOUNT(0));
		if ((reg & UDC_DWC3_GEVNTCOUNT_EVNTCOUNT_MASK) == 0) {
			break;
		}

		/* Fetch the latest event */
		if (IS_ENABLED(CONFIG_DCACHE)) {
			sys_cache_data_invd_range(
				(void *)cfg->evt_buf,
				sizeof(uint32_t) * CONFIG_UDC_DWC3_EVENTS_NUM);
		}
		evt = cfg->evt_buf[priv->evt_next];

		/* Move to next event entry for both hardware and software */
		sys_write32(sizeof(uint32_t), base + UDC_DWC3_GEVNTCOUNT(0));
		priv->evt_next = (priv->evt_next + 1) % CONFIG_UDC_DWC3_EVENTS_NUM;

		/* Process the event that just got extracted from the ring buffer */
		udc_dwc3_handle_event(dev, evt);
	}

	/* Allow further interrupts */
	sys_clear_bits(base + UDC_DWC3_GEVNTSIZ(0), UDC_DWC3_GEVNTSIZ_EVNTINTRPTMASK);

	udc_unlock_internal(dev);
}

static void udc_dwc3_irq_handler(void *const ptr)
{
	const struct device *const dev = ptr;
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);

	/* Disable further interrupts until all events are processed */
	sys_set_bits(base + UDC_DWC3_GEVNTSIZ(0), UDC_DWC3_GEVNTSIZ_EVNTINTRPTMASK);

	k_work_submit_to_queue(udc_get_work_q(), &priv->event_work);
}

/*
 * UDC API
 *
 * Interface called by Zehpyr from the upper levels of abstractions.
 */

static int udc_dwc3_ep_enqueue(const struct device *const dev,
			       struct udc_ep_config *const ep_cfg,
			       struct net_buf *const buf)
{
	struct udc_dwc3_ep_data *const ep_data =
		CONTAINER_OF(ep_cfg, struct udc_dwc3_ep_data, cfg);
	const struct udc_buf_info bi = *udc_get_buf_info(buf);

	LOG_DBG("Enqueueing buf %p, data %p, size %u, len %u, ep 0x%02x %u:%u:%u",
		(void *)buf, (void *)buf->data, buf->size, buf->len, ep_cfg->addr,
		bi.setup, bi.data, bi.status);

	/* Hand the buffer to the controller: data written out, no line left to evict over it. */
	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		dwc3_cache_flush_net_buf(buf);
	} else {
		dwc3_cache_invd_net_buf(buf);
	}

	udc_buf_put(ep_cfg, buf);

	if (USB_EP_GET_IDX(ep_data->cfg.addr) == 0) {
		k_work_submit_to_queue(udc_get_work_q(), &ep_data->work);
	} else {
		/* Process this buffer along with other waiting */
		LOG_DBG("submitting to EP 0x%02x", ep_cfg->addr);
		k_work_submit_to_queue(udc_get_work_q(), &ep_data->work);
	}

	return 0;
}

static int udc_dwc3_ep_dequeue(const struct device *const dev,
			       struct udc_ep_config *const ep_cfg)
{
	struct udc_dwc3_ep_data *const ep_data =
		CONTAINER_OF(ep_cfg, struct udc_dwc3_ep_data, cfg);
	int ret;

	LOG_DBG("Dequeueing all active buffers for endpoitn 0x%02x", ep_cfg->addr);

	if (ep_cfg->stat.enabled) {
		ret = udc_dwc3_depcmd_end_xfer(dev, ep_data, UDC_DWC3_DEPCMD_HIPRI_FORCERM);
		if (ret != 0) {
			return ret;
		}
	}

	/* Cancel local FIFO buffers for this endpoint */
	if (USB_EP_GET_IDX(ep_cfg->addr) > 0) {
		while (true) {
			struct net_buf *buf;

			buf = k_fifo_get(&ep_data->active, K_NO_WAIT);
			if (buf == NULL) {
				break;
			}

			ret = udc_submit_ep_event(dev, buf, -ECANCELED);
			if (ret != 0) {
				LOG_ERR("Failed to submit cancelled buffer %p back to the stack",
					buf);
				return ret;
			}
		}

		udc_dwc3_ring_reset(ep_data);
	}

	/* Cancel UDC common FIFO buffers for this endpoint */
	udc_ep_cancel_queued(dev, ep_cfg);

	udc_ep_set_busy(ep_cfg, false);

	if (USB_EP_GET_IDX(ep_cfg->addr) > 0) {
		ret = udc_dwc3_trb_nonctrl_init(dev, ep_data);
		k_work_submit_to_queue(udc_get_work_q(), &ep_data->work);
	}

	return ret;
}

static int udc_dwc3_ep_resume(const struct device *const dev,
			      struct udc_dwc3_ep_data *const ep_data)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	struct k_fifo fifo;
	struct net_buf *buf;
	int ret;

	/* Reset all ongoing transfers on non-control OUT endpoints */
	if (USB_EP_GET_IDX(ep_data->cfg.addr) > 0 && ep_data->cfg.stat.enabled) {
		ret = udc_dwc3_depcmd_clear_stall(dev, ep_data, UDC_DWC3_DEPCMD_HIPRI_FORCERM);
		if (ret != 0) {
			return ret;
		}
	}

	ret = udc_dwc3_depcmd_ep_config(dev, ep_data);
	if (ret != 0) {
		return ret;
	}

	ret = udc_dwc3_depcmd_ep_xfer_config(dev, ep_data);
	if (ret != 0) {
		return ret;
	}

	if (USB_EP_GET_IDX(ep_data->cfg.addr) > 0) {
		ret = udc_dwc3_trb_nonctrl_init(dev, ep_data);
		if (ret != 0) {
			return ret;
		}

		/*
		 * Resubmit all endpoints that were cancelled but not removed from the FIFO.
		 * For instance udc_dwc3_ep_enqueue() calls memset() over the input buffer.
		 */

		k_fifo_init(&fifo);

		while (true) {
			buf = k_fifo_get(&ep_data->active, K_NO_WAIT);
			if (buf == NULL) {
				break;
			}

			k_fifo_put(&fifo, buf);
		}

		while (true) {
			buf = k_fifo_get(&fifo, K_NO_WAIT);
			if (buf == NULL) {
				break;
			}

			ret = udc_dwc3_ep_enqueue(dev, &ep_data->cfg, buf);
			if (ret != 0) {
				LOG_ERR("More active buffers than TRB slots, unexpected");
				return ret;
			}
		}
	}

	/* Starting from here, the endpoint can be used */
	sys_set_bits(base + UDC_DWC3_DALEPENA, UDC_DWC3_DALEPENA_USBACTEP(ep_data->epn));

	/* The worker arms the buffers of the FIFO again, those the ring held first. */
	if (USB_EP_GET_IDX(ep_data->cfg.addr) > 0) {
		k_work_submit_to_queue(udc_get_work_q(), &ep_data->work);
	}

	return 0;
}

static int udc_dwc3_ep_enable(const struct device *const dev, struct udc_ep_config *const ep_cfg)
{
	struct udc_dwc3_ep_data *const ep_data = (struct udc_dwc3_ep_data *)ep_cfg;
	int ret;

	LOG_DBG("Enabling endpoint 0x%02x", ep_data->cfg.addr);

	if (ep_data->cfg.addr == USB_CONTROL_EP_IN) {
		/* To trigger a reconfiguration of the TX FIFO */
		ret = udc_dwc3_depcmd_end_xfer(dev, ep_data, UDC_DWC3_DEPCMD_HIPRI_FORCERM);
		if (ret != 0) {
			return ret;
		}

		ret = udc_dwc3_depcmd_ep_config(dev, ep_data);
		if (ret != 0) {
			return ret;
		}
	}

	if (USB_EP_GET_IDX(ep_data->cfg.addr) > 0) {
		ret = udc_dwc3_depcmd_end_xfer(dev, ep_data, 0);
		if (ret != 0) {
			return ret;
		}
	}

	return udc_dwc3_ep_resume(dev, ep_data);
}

static int udc_dwc3_ep_disable(const struct device *const dev, struct udc_ep_config *const ep_cfg)
{
	struct udc_dwc3_ep_data *ep_data = CONTAINER_OF(ep_cfg, struct udc_dwc3_ep_data, cfg);
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	struct net_buf *buf;
	int ret;

	LOG_DBG("Disabling EP 0x%02x", ep_cfg->addr);

	/* Disable the endpoint */
	sys_clear_bits(base + UDC_DWC3_DALEPENA, UDC_DWC3_DALEPENA_USBACTEP(ep_data->epn));

	/* Reset ongoing transfers */
	ret = udc_dwc3_depcmd_end_xfer(dev, ep_data, UDC_DWC3_DEPCMD_HIPRI_FORCERM);
	if (ret != 0) {
		return ret;
	}

	udc_ep_set_busy(ep_cfg, false);

	while (true) {
		buf = k_fifo_get(&ep_data->active, K_NO_WAIT);
		if (buf == NULL) {
			break;
		}

		dwc3_cache_invd_trb_buf(ep_data);
		if ((ep_data->trb_buf[ep_data->tail].ctrl & UDC_DWC3_TRB_CTRL_HWO) != 0) {
			LOG_WRN("TRB %u still in progress", ep_data->tail);
		}
		ep_data->tail = (ep_data->tail + 1) % (CONFIG_UDC_DWC3_TRB_NUM - 1);

		ret = udc_submit_ep_event(dev, buf, -ECANCELED);
		if (ret != 0) {
			LOG_ERR("Failed to submit cancelled buffer %p back to the stack", buf);
			return ret;
		}
	}

	memset(ep_data->trb_buf, 0, sizeof(*ep_data->trb_buf) * (CONFIG_UDC_DWC3_TRB_NUM - 1));
	dwc3_cache_flush_trb_buf(ep_data);
	udc_dwc3_ring_reset(ep_data);

	return 0;
}

static int udc_dwc3_ep_set_halt(const struct device *const dev,
				struct udc_ep_config *const ep_cfg)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	struct udc_dwc3_ep_data *ep_data = CONTAINER_OF(ep_cfg, struct udc_dwc3_ep_data, cfg);
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	int ret;

	LOG_INF("Setting stall for endpoint 0x%02x", ep_cfg->addr);

	if (ep_data->cfg.addr == USB_CONTROL_EP_IN ||
	    ep_data->cfg.addr == USB_CONTROL_EP_OUT) {
		/* Reset the control endpoint state machine */

		ret = udc_dwc3_depcmd_end_xfer(dev, &cfg->ep_data[0], 0);
		if (ret != 0) {
			return ret;
		}

		ret = udc_dwc3_depcmd_end_xfer(dev, &cfg->ep_data[1], 0);
		if (ret != 0) {
			return ret;
		}

		/* Apply the stall flag on the OUT direction */

		ret = udc_dwc3_depcmd_set_stall(dev, &cfg->ep_data[0]);
		if (ret != 0) {
			return ret;
		}

		priv->expected_ctrl_type = UDC_DWC3_CTRL_SETUP;

		udc_ep_set_busy(&cfg->ep_data[0].cfg, false);
		udc_ep_set_busy(&cfg->ep_data[1].cfg, false);
	} else {
		ret = udc_dwc3_depcmd_set_stall(dev, ep_data);
		if (ret != 0) {
			return ret;
		}

		ep_data->cfg.stat.halted = true;
	}

	return 0;
}

static int udc_dwc3_ep_clear_halt(const struct device *const dev,
				  struct udc_ep_config *const ep_cfg)
{
	struct udc_dwc3_ep_data *const ep_data = CONTAINER_OF(ep_cfg, struct udc_dwc3_ep_data, cfg);
	int ret;

	LOG_INF("Clearing stall for ep 0x%02x", ep_cfg->addr);

	if (USB_EP_GET_IDX(ep_data->cfg.addr) == 0) {
		return 0;
	}

	ret = udc_dwc3_depcmd_clear_stall(dev, ep_data, UDC_DWC3_DEPCMD_HIPRI_FORCERM);
	if (ret != 0) {
		return ret;
	}

	ep_data->cfg.stat.halted = false;

	/* Resume halted previously transfers */
	k_work_submit_to_queue(udc_get_work_q(), &ep_data->work);

	return 0;
}

static int udc_dwc3_set_address(const struct device *const dev, const uint8_t addr)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	uint32_t reg;

	LOG_INF("Setting address to %u", addr);

	/* Configure the new address */
	reg = sys_read32(base + UDC_DWC3_DCFG);
	reg &= ~UDC_DWC3_DCFG_DEVADDR_MASK;
	reg |= FIELD_PREP(UDC_DWC3_DCFG_DEVADDR_MASK, addr);
	sys_write32(reg, base + UDC_DWC3_DCFG);

	return 0;
}

static enum udc_bus_speed udc_dwc3_device_speed(const struct device *const dev)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	uint32_t reg;

	reg = sys_read32(base + UDC_DWC3_DSTS);

	if ((reg & UDC_DWC3_DSTS_CONNECTSPD_MASK) == UDC_DWC3_DSTS_CONNECTSPD_HS) {
		LOG_INF("UDC_BUS_SPEED_HS");
		return UDC_BUS_SPEED_HS;
	}

	if ((reg & UDC_DWC3_DSTS_CONNECTSPD_MASK) == UDC_DWC3_DSTS_CONNECTSPD_FS) {
		LOG_INF("UDC_BUS_SPEED_FS");
		return UDC_BUS_SPEED_FS;
	}

	if ((reg & UDC_DWC3_DSTS_CONNECTSPD_MASK) == UDC_DWC3_DSTS_CONNECTSPD_SS) {
		LOG_INF("UDC_BUS_SPEED_SS");
		return UDC_BUS_SPEED_SS;
	}

	LOG_ERR("Unknown device speed");
	return UDC_BUS_UNKNOWN;
}

static int udc_dwc3_enable(const struct device *const dev)
{
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	int ret;

	LOG_INF("Enabling DWC3 driver");

	ret = udc_dwc3_quirk_enable(dev);
	if (ret != 0) {
		return ret;
	}

	/* First packet to be expected */
	priv->expected_ctrl_type = UDC_DWC3_CTRL_SETUP;

	/* Enable the DWC3 events */
	sys_set_bits(base + UDC_DWC3_DCTL, UDC_DWC3_DCTL_RUNSTOP);

	return 0;
}

static int udc_dwc3_disable(const struct device *const dev)
{
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	int ret;

	LOG_DBG("Disabling DWC3 driver");

	sys_clear_bits(base + UDC_DWC3_DCTL, UDC_DWC3_DCTL_RUNSTOP);

	ret = udc_dwc3_quirk_disable(dev);
	if (ret != 0) {
		return ret;
	}

	return 0;
}

static int udc_dwc3_init(const struct device *const dev)
{
	const struct udc_dwc3_config *const cfg = dev->config;
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	uint32_t reg;
	int ret;

	LOG_DBG("Initializing the DWC3 core (%s)", dev->name);

	ret = udc_dwc3_quirk_init(dev);
	if (ret != 0) {
		return ret;
	}

	/* Issue a soft reset to the core and USB2 and USB3 PHY */
	sys_set_bits(base + UDC_DWC3_GCTL, UDC_DWC3_GCTL_CORESOFTRESET);
	sys_set_bits(base + UDC_DWC3_GUSB3PIPECTL, UDC_DWC3_GUSB3PIPECTL_PHYSOFTRST);
	sys_set_bits(base + UDC_DWC3_GUSB2PHYCFG, UDC_DWC3_GUSB2PHYCFG_PHYSOFTRST);

	k_sleep(K_USEC(100));

	/* Terminate the reset of the USB2 and USB3 PHY first */
	sys_clear_bits(base + UDC_DWC3_GUSB3PIPECTL, UDC_DWC3_GUSB3PIPECTL_PHYSOFTRST);
	sys_clear_bits(base + UDC_DWC3_GUSB2PHYCFG, UDC_DWC3_GUSB2PHYCFG_PHYSOFTRST);

	/* Terminate the reset of the DWC3 core after it */
	sys_clear_bits(base + UDC_DWC3_GCTL, UDC_DWC3_GCTL_CORESOFTRESET);

	k_sleep(K_USEC(100));

	/* The USB core was reset, configure it as documented */
	ret = udc_dwc3_on_soft_reset(dev);
	if (ret != 0) {
		LOG_ERR("Failed to reset core: %d", ret);
		return ret;
	}

	/* Configure the control OUT endpoint for USB2 speeds */
	ret = udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL, 64, 0);
	if (ret != 0) {
		LOG_ERR("could not enable control OUT ep: %d", ret);
		return ret;
	}

	/* Configure the control IN endpoint for USB2 speeds */
	ret = udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL, 64, 0);
	if (ret != 0) {
		LOG_ERR("could not enable control IN ep: %d", ret);
		return ret;
	}

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS0);
	LOG_DBG("GHWPARAMS0 = 0x%08x", reg);

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS1);
	LOG_DBG("GHWPARAMS1 = 0x%08x", reg);

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS2);
	LOG_DBG("GHWPARAMS2 = 0x%08x", reg);

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS3);
	LOG_DBG("GHWPARAMS3 = 0x%08x", reg);

	LOG_DBG("- GHWPARAMS3_CACHE_TOTAL_XFER_RESOURCES %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS3_CACHE_TOTAL_XFER_RESOURCES_MASK, reg));
	LOG_DBG("- GHWPARAMS3_NUM_IN_EPS %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS3_NUM_IN_EPS_MASK, reg));
	LOG_DBG("- GHWPARAMS3_NUM_EPS %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS3_NUM_EPS_MASK, reg));

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS4);
	LOG_DBG("GHWPARAMS4 = 0x%08x", reg);

	LOG_DBG("- BMU_LSP_DEPTH: %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS4_BMU_LSP_DEPTH_MASK, reg));
	LOG_DBG("- BMU_PTL_DEPTH: %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS4_BMU_PTL_DEPTH_M1_MASK, reg) + 1);
	LOG_DBG("- CACHE_TRBS_PER_TRANSFER: %lu",
		FIELD_GET(UDC_DWC3_GHWPARAMS4_CACHE_TRBS_PER_TRANSFER_MASK, reg));

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS5);
	LOG_DBG("GHWPARAMS5 = 0x%08x", reg);

	LOG_DBG("- GHWPARAMS5_DFQ_FIFO_DEPTH: %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS5_DFQ_FIFO_DEPTH_MASK, reg));
	LOG_DBG("- GHWPARAMS5_DWQ_FIFO_DEPTH: %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS5_DWQ_FIFO_DEPTH_MASK, reg));
	LOG_DBG("- GHWPARAMS5_TXQ_FIFO_DEPTH: %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS5_TXQ_FIFO_DEPTH_MASK, reg));
	LOG_DBG("- GHWPARAMS5_RXQ_FIFO_DEPTH: %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS5_RXQ_FIFO_DEPTH_MASK, reg));
	LOG_DBG("- GHWPARAMS5_BMU_BUSGM_DEPTH: %lu locations",
		FIELD_GET(UDC_DWC3_GHWPARAMS5_BMU_BUSGM_DEPTH_MASK, reg));

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS6);
	LOG_DBG("GHWPARAMS6 = 0x%08x", reg);

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS7);
	LOG_DBG("GHWPARAMS7 = 0x%08x", reg);

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS8);
	LOG_DBG("GHWPARAMS8 = 0x%08x", reg);

	LOG_DBG("Event buffer is %u bytes", sys_read32(base + UDC_DWC3_GEVNTSIZ(0)));

	/* Enable the IRQ line, on/off control happening via UDC_DWC3_GEVNTSIZ_EVNTINTRPTMASK */
	cfg->irq_enable_func();

	return 0;
}

static const struct udc_api udc_dwc3_api = {
	.lock = udc_dwc3_lock,
	.unlock = udc_dwc3_unlock,
	.device_speed = udc_dwc3_device_speed,
	.init = udc_dwc3_init,
	.enable = udc_dwc3_enable,
	.disable = udc_dwc3_disable,
	.shutdown = udc_dwc3_shutdown,
	.set_address = udc_dwc3_set_address,
	.ep_enable = udc_dwc3_ep_enable,
	.ep_disable = udc_dwc3_ep_disable,
	.ep_set_halt = udc_dwc3_ep_set_halt,
	.ep_clear_halt = udc_dwc3_ep_clear_halt,
	.ep_enqueue = udc_dwc3_ep_enqueue,
	.ep_dequeue = udc_dwc3_ep_dequeue,
};

static void udc_dwc3_ep_worker(struct k_work *const work)
{
	struct udc_dwc3_ep_data *const ep_data = CONTAINER_OF(work, struct udc_dwc3_ep_data, work);
	const struct device *const dev = ep_data->dev;
	const mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, base);
	int ret;

	LOG_DBG("checking for pending transfers for EP 0x%02x", ep_data->cfg.addr);

	udc_lock_internal(dev, K_FOREVER);

	if (ep_data->cfg.stat.halted || !ep_data->cfg.stat.enabled ||
	    (sys_read32(base + UDC_DWC3_DCTL) & UDC_DWC3_DCTL_RUNSTOP) == 0) {
		LOG_DBG("endpoint is not running, not processing buffers");
		goto end;
	}

	do {
		ret = udc_dwc3_trb_bulk(dev, ep_data);
	} while (ret == 0);
end:
	udc_unlock_internal(dev);
}

/*
 * Initialize the controller and endpoints capabilities,
 * register endpoint structures, no hardware I/O yet.
 */
static int udc_dwc3_driver_preinit(const struct device *const dev)
{
	struct udc_dwc3_data *const priv = udc_get_private(dev);
	const struct udc_dwc3_config *const cfg = dev->config;
	struct udc_data *const data = dev->data;
	struct udc_dwc3_ep_data *ep_data;
	uint32_t num_out_eps;
	uint32_t num_in_eps;
	mm_reg_t base;
	uint32_t reg;
	int ret;

	/* Enable the clock for register access */
#if DT_ANY_COMPAT_HAS_PROP_STATUS_OKAY(snps_dwc3, clocks)
	if (cfg->clock_dev != NULL) {
		if (!device_is_ready(cfg->clock_dev)) {
			LOG_ERR("Clock source device %s not ready", cfg->clock_dev->name);
			return -ENODEV;
		}

		ret = clock_control_on(cfg->clock_dev, cfg->clock_id);
		if (ret != 0) {
			LOG_ERR("Failed to enable clock %s for %s: %d",
				cfg->clock_dev->name, dev->name, ret);
			return ret;
		}
	}
#endif

	ret = udc_dwc3_quirk_preinit(dev);
	if (ret != 0) {
		return ret;
	}

	DEVICE_MMIO_NAMED_MAP(dev, base, K_MEM_CACHE_NONE);

	base = DEVICE_MMIO_NAMED_GET(dev, base);

	k_mutex_init(&data->mutex);
	k_work_init(&priv->event_work, udc_dwc3_event_worker);

	data->caps.hs = true;
	data->caps.rwup = false;
	data->caps.addr_before_status = true;
	data->caps.mps0 = UDC_MPS0_64;

	/* Control OUT endpoint */

	ep_data = &cfg->ep_data[0];
	k_fifo_init(&ep_data->active);
	k_work_init(&ep_data->work, udc_dwc3_ctrl_worker);
	ep_data->dev = dev;
	ep_data->cfg.addr = USB_CONTROL_EP_OUT;
	ep_data->cfg.caps.out = 1;
	ep_data->cfg.caps.control = 1;
	ep_data->cfg.caps.mps = MAX_PACKET_SIZE;
	ep_data->trb_buf = cfg->trb_buf[0];
	ep_data->epn = 0;

	ret = udc_register_ep(dev, &ep_data->cfg);
	if (ret != 0) {
		LOG_ERR("Failed to register endpoint");
		return ret;
	}

	/* Control IN endpoint */

	ep_data = &cfg->ep_data[1];
	k_fifo_init(&ep_data->active);
	k_work_init(&ep_data->work, udc_dwc3_ctrl_worker);
	ep_data->dev = dev;
	ep_data->cfg.addr = USB_CONTROL_EP_IN;
	ep_data->cfg.caps.in = 1;
	ep_data->cfg.caps.control = 1;
	ep_data->cfg.caps.mps = MAX_PACKET_SIZE;
	ep_data->trb_buf = cfg->trb_buf[1];
	ep_data->epn = 1;

	ret = udc_register_ep(dev, &ep_data->cfg);
	if (ret != 0) {
		LOG_ERR("Failed to register endpoint");
		return ret;
	}

	/* Non-control endpoints */

	reg = sys_read32(base + UDC_DWC3_GHWPARAMS3);
	num_in_eps = FIELD_GET(UDC_DWC3_GHWPARAMS3_NUM_IN_EPS_MASK, reg);
	num_out_eps = FIELD_GET(UDC_DWC3_GHWPARAMS3_NUM_EPS_MASK, reg) - num_in_eps;

	/* Physical endpoint numbers are encoded as: { IDX[6:0], DIR[0] } */
	for (unsigned int epn = 2; epn < MAX_ENDPOINTS; epn++) {
		if ((epn & 1) == 0 && (epn >> 1) >= num_out_eps) {
			continue;
		}
		if ((epn & 1) == 1 && (epn >> 1) >= num_in_eps) {
			continue;
		}

		ep_data = &cfg->ep_data[epn];
		k_fifo_init(&ep_data->active);
		k_work_init(&ep_data->work, udc_dwc3_ep_worker);
		ep_data->dev = dev;
		ep_data->cfg.addr = (epn & 1) << 7 | (epn >> 1);
		ep_data->cfg.caps.in = (epn & 1) == 1;
		ep_data->cfg.caps.out = (epn & 1) == 0;
		ep_data->cfg.caps.bulk = 1;
		ep_data->cfg.caps.interrupt = 1; /* for not supported but faked for CDC ACM */
		ep_data->cfg.caps.iso = 0;
		ep_data->cfg.caps.mps = MAX_PACKET_SIZE;
		ep_data->trb_buf = cfg->trb_buf[epn];
		ep_data->epn = epn;

		LOG_DBG("Registering endpoint 0x%02x (epn %u)", ep_data->cfg.addr, ep_data->epn);

		ret = udc_register_ep(dev, &ep_data->cfg);
		if (ret != 0) {
			LOG_ERR("Failed to register endpoint");
			return ret;
		}
	}

	return 0;
}

#define UDC_DWC3_CLOCKS_DEFINE(n)						\
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, clocks), (				\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),		\
		.clock_id = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, clkid), \
	))

#define UDC_DWC3_PHY_TYPE_DEFINE(n)						\
	.usb2_phy_type =							\
	CONCAT(UDC_DWC3_USB2_PHY_TYPE_, DT_INST_STRING_UPPER_TOKEN(n, usb2_phy_type)),

#define UDC_DWC3_DEVICE_DEFINE(n)						\
	UDC_DWC3_QUIRK_DEFINE(n);						\
										\
	static void udc_dwc3_irq_enable_func_##n(void)				\
	{									\
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),		\
			    udc_dwc3_irq_handler, DEVICE_DT_INST_GET(n), 0);	\
		irq_enable(DT_INST_IRQN(n));					\
	}									\
										\
	static void udc_dwc3_irq_disable_func_##n(void)				\
	{									\
		irq_disable(DT_INST_IRQN(n));					\
	}									\
										\
	static __nocache struct udc_dwc3_trb udc_dwc3_trb_buf_##n		\
		[MAX_ENDPOINTS][CONFIG_UDC_DWC3_TRB_NUM] __aligned(16);		\
										\
	static __nocache uint32_t udc_dwc3_dma_evt_buf_##n			\
		[CONFIG_UDC_DWC3_EVENTS_NUM]					\
		__aligned(CONFIG_UDC_DWC3_EVENTS_NUM * sizeof(uint32_t));	\
										\
	static struct udc_dwc3_ep_data udc_dwc3_ep_data_##n			\
		[MAX_ENDPOINTS];						\
										\
	static const struct udc_dwc3_config udc_dwc3_config_##n = {		\
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(base, DT_DRV_INST(n)),	\
		.quirk_functions = &udc_dwc3_quirk_functions_##n,		\
		.quirk_data = &udc_dwc3_quirk_data_##n,				\
		.quirk_config = &udc_dwc3_quirk_config_##n,			\
		.ep_data  = udc_dwc3_ep_data_##n,				\
		.trb_buf = udc_dwc3_trb_buf_##n,				\
		.evt_buf = udc_dwc3_dma_evt_buf_##n,				\
		.irq_enable_func = udc_dwc3_irq_enable_func_##n,		\
		.irq_disable_func = udc_dwc3_irq_disable_func_##n,		\
		UDC_DWC3_PHY_TYPE_DEFINE(n)					\
		UDC_DWC3_CLOCKS_DEFINE(n)					\
	};									\
										\
	static struct udc_dwc3_data udc_dwc3_priv_##n = {			\
		.dev = DEVICE_DT_INST_GET(n),					\
	};									\
										\
	static struct udc_data udc_data_##n = {					\
		.mutex = Z_MUTEX_INITIALIZER(udc_data_##n.mutex),		\
		.priv = &udc_dwc3_priv_##n,					\
	};									\
										\
	DEVICE_DT_INST_DEFINE(n, udc_dwc3_driver_preinit, NULL, &udc_data_##n,	\
			      &udc_dwc3_config_##n, POST_KERNEL,		\
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE,		\
			      &udc_dwc3_api);

DT_INST_FOREACH_STATUS_OKAY(UDC_DWC3_DEVICE_DEFINE)
