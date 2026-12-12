/*
 * Copyright (c) 2026 Roman Leonov <jam_roma@yahoo.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT snps_dwc2

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/cache.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/usb/usb_ch9.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(uhc_dwc2, CONFIG_UHC_DRIVER_LOG_LEVEL);

#include "uhc_dwc2.h"

#define DEBOUNCE_DELAY_MS	CONFIG_UHC_DWC2_DEBOUNCE_DELAY_MS
#define RESET_HOLD_MS		CONFIG_UHC_DWC2_RESET_HOLD_MS
#define RESET_RECOVERY_MS	CONFIG_UHC_DWC2_RESET_RECOVERY_MS
#define SET_ADDR_DELAY_MS	CONFIG_UHC_DWC2_SET_ADDR_DELAY_MS
#define MAX_CHANNELS		16
#define MAX_CHANNEL_DATA	(2U * MAX_CHANNELS)
#define PERIODIC_FRAME_MASK	0x3FFFU
#define PERIODIC_FRAME_HALF	0x2000U

enum uhc_dwc2_event {
	/* A device has been connected to the port */
	UHC_DWC2_EVENT_PORT_CONNECTION,
	/* A device is connected to the port but has not been reset. */
	UHC_DWC2_EVENT_PORT_DISABLED,
	/* A device disconnection has been detected */
	UHC_DWC2_EVENT_PORT_DISCONNECTION,
	/* Port error detected */
	UHC_DWC2_EVENT_PORT_ERROR,
	/* Overcurrent detected */
	UHC_DWC2_EVENT_PORT_OVERCURRENT,
	/* A queued transfer has been marked for cancellation */
	UHC_DWC2_EVENT_DEQUEUE,
	/* USB host stack requested suspend */
	UHC_DWC2_EVENT_SUSPEND,
	/* USB host stack requested resume or device initiated Remote Wakeup */
	UHC_DWC2_EVENT_RESUME,
	/* An indication of SOF, micro SOF or Keep-Alive */
	UHC_DWC2_EVENT_SOF,
	/* First of MAX_CHANNELS pending channel event bits, keep last */
	UHC_DWC2_EVENT_PORT_PEND_CHANNEL,
};

enum uhc_dwc2_channel_event {
	/* The channel has completed a transfer. Channel is now halted */
	UHC_DWC2_CHANNEL_EVENT_CPLT,
	/* The channel has completed a transfer. Request STALLed. Channel is now halted */
	UHC_DWC2_CHANNEL_EVENT_STALL,
	/* The channel has encountered an error. Channel is now halted */
	UHC_DWC2_CHANNEL_EVENT_ERROR,
	/* Need to release the channel for the next transfer */
	UHC_DWC2_CHANNEL_DO_RELEASE,
	/* Need to submit the transfer after channel error. Channel is now halted */
	UHC_DWC2_CHANNEL_DO_REINIT,
	/* Need to rewind the buffer being transmitted. Channel is now halted */
	UHC_DWC2_CHANNEL_DO_REWIND,
	/* The channel is periodic, active and wait for scheduling. Channel is now halted */
	UHC_DWC2_CHANNEL_DO_WAIT_SOF,
	/* Need to give the channel to a waiting transfer. Channel is now halted */
	UHC_DWC2_CHANNEL_DO_PARK,
	/* The transfer was cancelled. Channel is now halted */
	UHC_DWC2_CHANNEL_EVENT_CANCELLED,
};

#define EPSIZE_BULK_FS			64U
#define EPSIZE_BULK_HS			512U

/* Mask to clear HPRT register */
#define USB_DWC2_HPRT_W1C_MSK		(USB_DWC2_HPRT_PRTENA |			\
					 USB_DWC2_HPRT_PRTCONNDET |		\
					 USB_DWC2_HPRT_PRTENCHNG |		\
					 USB_DWC2_HPRT_PRTOVRCURRCHNG)

/* Mask of errors received for host channels (STALL excluded) */
#define USB_DWC2_HCINT_ERRORS		(USB_DWC2_HCINT_AHBERR |		\
					 USB_DWC2_HCINT_XACTERR |		\
					 USB_DWC2_HCINT_BBLERR |		\
					 USB_DWC2_HCINT_FRMOVRUN |		\
					 USB_DWC2_HCINT_DTGERR)

/* Mask of reason of transfer completion for host channels */
#define USB_DWC2_HCINT_CPLT_BITS	(USB_DWC2_HCINT_XFERCOMPL |		\
					 USB_DWC2_HCINT_STALL |			\
					 USB_DWC2_HCINT_BBLERR |		\
					 USB_DWC2_HCINT_XACTERR)

/* Mask of the status interrupt bits for port */
#define USB_DWC2_GINTSTS_BITS		(USB_DWC2_GINTSTS_PRTINT |		\
					 USB_DWC2_GINTSTS_HCHINT |		\
					 USB_DWC2_GINTSTS_WKUPINT|		\
					 USB_DWC2_GINTSTS_SOF)

/* TODO: rename to pipe_data and expand with udev or to move one level higher */
struct uhc_dwc2_channel_data {
	/* The slot holds the state of an endpoint */
	bool used;
	/* Address of the device this endpoint state belongs to */
	uint8_t addr;
	/* Endpoint address this state belongs to */
	uint8_t ep;
	/* PID value, used for the next data stage transfer */
	uint8_t next_pid;
	/* Next scheduled frame for the periodic transfer */
	uint16_t scheduled_frame;
	/* Periodic transfer has been queued and active */
	bool periodic_started;
	/* Periodic transfer has been scheduled and waiting for the SOF */
	bool periodic_scheduled;
	/* Transfer of the endpoint queued without a channel, see ch_park() */
	struct uhc_transfer *parked;
};

struct uhc_dwc2_channel {
	/* Index of the channel */
	uint8_t index;
	/* Accessed in ISR. Number of error to track errors for transactions. */
	uint8_t error_count;
	/* Set while a halt was initiated to cancel the transfer. */
	bool halt_cancel;
	/* Set while a halt was initiated to give the channel to a waiting transfer */
	bool halt_park;
	/* Used to save pending completion bits, while waiting channel to be halted. */
	uint32_t hcint_cplt_pending;
	/* Cached pointer to channel registers */
	const struct usb_dwc2_host_chan *regs;
	/* Pointer to the transfer */
	struct uhc_transfer *xfer;
	/* Channel events */
	atomic_t events;
	/* Channel transfer helpers */
	uint32_t length;
	/* Channel transfer data helpers */
	struct uhc_dwc2_channel_data *data;
};

struct uhc_dwc2_data {
	DEVICE_MMIO_NAMED_RAM(core);
	struct k_thread thread;
	/* Event bitmask the driver thread waits for */
	struct k_event events;
	/* Semaphore used to indicate that port is enabled */
	struct k_sem sem_port_enabled;
	/* Port channels */
	struct uhc_dwc2_channel ch[MAX_CHANNELS];
	/* Channels specific transfer related parameters */
	struct uhc_dwc2_channel_data ch_data[MAX_CHANNEL_DATA];
	/* Number of channels, available on the hardware */
	uint32_t numhstchnl;
	/* Largest transfer size and packet count a channel is programmed with */
	uint32_t max_xfersize;
	uint32_t max_pktcnt;
	/* Number of channels currently not claimed */
	uint32_t free_chs;
	/* Transfers wait for a channel, see submit_pending() */
	atomic_t waiting;
	/* Root port does the debounce of connection/disconnection */
	bool debouncing;
	/* Root port has an attached device */
	bool has_device;
};

struct usb_dwc2_reg *uhc_dwc2_get_base(const struct device *dev)
{
	return (struct usb_dwc2_reg *)DEVICE_MMIO_NAMED_GET(dev, core);
}

/*
 * The state of an endpoint is kept by device address: the address is unique
 * on the bus while the device is there, and a device that is gone leaves its
 * state at an address that the next device given that address takes over
 * (see ch_complete()). A struct usb_device can be reused for another device.
 */
static struct uhc_dwc2_channel_data *ch_data_find(struct uhc_dwc2_data *priv,
						  const uint8_t addr,
						  const uint8_t ep)
{
	for (uint8_t idx = 0; idx < ARRAY_SIZE(priv->ch_data); idx++) {
		struct uhc_dwc2_channel_data *data = &priv->ch_data[idx];

		if (data->used && data->addr == addr && data->ep == ep) {
			return data;
		}
	}

	return NULL;
}

static struct uhc_dwc2_channel_data *ch_data_get(struct uhc_dwc2_data *priv,
						 const uint8_t addr,
						 const uint8_t ep)
{
	struct uhc_dwc2_channel_data *ch_data = ch_data_find(priv, addr, ep);

	if (ch_data != NULL) {
		return ch_data;
	}

	for (uint8_t idx = 0; idx < ARRAY_SIZE(priv->ch_data); idx++) {
		if (!priv->ch_data[idx].used) {
			ch_data = &priv->ch_data[idx];
			break;
		}
	}

	if (ch_data == NULL) {
		return NULL;
	}

	*ch_data = (struct uhc_dwc2_channel_data) {
		.used = true,
		.addr = addr,
		.ep = ep,
		.next_pid = USB_DWC2_HCTSIZ_PID_DATA0,
	};

	return ch_data;
}

static inline uint32_t calc_packet_count(const uint32_t size, const uint16_t mps)
{
	if (size == 0) {
		return 1; /* in Buffer DMA mode Zero Length Packet still counts as 1 packet */
	} else {
		return DIV_ROUND_UP(size, mps);
	}
}

static inline bool periodic_frame_overrun(uint16_t current_frame, uint16_t scheduled_frame)
{
	uint16_t delta;

	delta = (scheduled_frame - current_frame) & PERIODIC_FRAME_MASK;

	/* When delta == 0, it means the scheduled frame is already current
	 * and we missed the scheduling.
	 * A delta in the upper half of the frame-number space means
	 * the scheduled frame is behind current_frame.
	 */
	return delta == 0U || delta >= PERIODIC_FRAME_HALF;
}

static inline void dwc2_set_reset(struct usb_dwc2_reg *const base, const bool reset)
{
	uint32_t hprt;

	hprt = sys_read32((mem_addr_t)&base->hprt);
	if (reset) {
		hprt |= USB_DWC2_HPRT_PRTRST;
	} else {
		hprt &= ~USB_DWC2_HPRT_PRTRST;
	}
	sys_write32(hprt & (~USB_DWC2_HPRT_W1C_MSK), (mem_addr_t)&base->hprt);
}

static inline void dwc2_set_power(struct usb_dwc2_reg *const base, const bool power)
{
	uint32_t hprt;

	hprt = sys_read32((mem_addr_t)&base->hprt);
	if (power) {
		hprt |= USB_DWC2_HPRT_PRTPWR;
	} else {
		hprt &= ~USB_DWC2_HPRT_PRTPWR;
	}
	sys_write32(hprt & (~USB_DWC2_HPRT_W1C_MSK), (mem_addr_t)&base->hprt);
}

static int dwc2_flush_rx_fifo(struct usb_dwc2_reg *const base)
{
	const k_timepoint_t timepoint = sys_timepoint_calc(K_MSEC(100));

	sys_write32(USB_DWC2_GRSTCTL_RXFFLSH, (mem_addr_t)&base->grstctl);

	while (sys_read32((mem_addr_t)&base->grstctl) & USB_DWC2_GRSTCTL_RXFFLSH) {
		k_busy_wait(1);

		if (sys_timepoint_expired(timepoint)) {
			LOG_ERR("Wait for RXFFLSH timeout");
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static int dwc2_flush_tx_fifo(struct usb_dwc2_reg *const base, const uint8_t fnum)
{
	const k_timepoint_t timepoint = sys_timepoint_calc(K_MSEC(100));
	uint32_t grstctl;

	grstctl = usb_dwc2_set_grstctl_txfnum(fnum) | USB_DWC2_GRSTCTL_TXFFLSH;
	sys_write32(grstctl, (mem_addr_t)&base->grstctl);

	while (sys_read32((mem_addr_t)&base->grstctl) & USB_DWC2_GRSTCTL_TXFFLSH) {
		k_busy_wait(1);

		if (sys_timepoint_expired(timepoint)) {
			LOG_ERR("Wait for TXFFLSH timeout");
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static void dwc2_config_timings(struct usb_dwc2_reg *const base)
{
	uint32_t gusbcfg = sys_read32((mem_addr_t)&base->gusbcfg);
	uint32_t ghwcfg2 = sys_read32((mem_addr_t)&base->ghwcfg2);
	uint32_t hcfg = sys_read32((mem_addr_t)&base->hcfg);
	uint32_t hfir = sys_read32((mem_addr_t)&base->hfir);
	uint32_t hprt = sys_read32((mem_addr_t)&base->hprt);
	uint32_t phy_clock_mhz = 0;
	uint32_t fslspclk = 0;
	uint32_t frint = 0;
	bool hs_phy = (usb_dwc2_get_ghwcfg2_hsphytype(ghwcfg2) != USB_DWC2_GHWCFG2_HSPHYTYPE_NO_HS);

	if (hs_phy) {
		fslspclk = USB_DWC2_HCFG_FSLSPCLKSEL_CLK3060;
		if (gusbcfg & USB_DWC2_GUSBCFG_PHYIF_16_BIT) {
			phy_clock_mhz = 30U;
		} else {
			phy_clock_mhz = 60U;
		}
	} else {
		fslspclk = USB_DWC2_HCFG_FSLSPCLKSEL_CLK48;
		phy_clock_mhz = 48U;
	}

	switch (usb_dwc2_get_hprt_prtspd(hprt)) {
	case USB_DWC2_HPRT_PRTSPD_HIGH:
		frint = 125U * phy_clock_mhz - 1U;
		break;
	case USB_DWC2_HPRT_PRTSPD_FULL:
		frint = 1000U * phy_clock_mhz - 1U;
		break;
	case USB_DWC2_HPRT_PRTSPD_LOW:
		if (hs_phy) {
			gusbcfg |= USB_DWC2_GUSBCFG_PHYLPWRCLKSEL_LP;
			sys_write32(gusbcfg, (mem_addr_t)&base->gusbcfg);

			frint = 1000U * phy_clock_mhz - 1U;
		} else {
			fslspclk = USB_DWC2_HCFG_FSLSPCLKSEL_CLK6;
			frint = 1000U * 6U - 1U;
		}
		break;
	default:
		LOG_WRN("Port has unexpected speed, configure FrInt for full speed");
		frint = 1000U * phy_clock_mhz - 1U;
		break;
	}

	hcfg &= ~USB_DWC2_HCFG_FSLSPCLKSEL_MASK;
	hcfg |= fslspclk << USB_DWC2_HCFG_FSLSPCLKSEL_POS;

	hfir &= ~USB_DWC2_HFIR_FRINT_MASK;
	hfir |= usb_dwc2_set_hfir_frint(frint);

	sys_write32(hcfg, (mem_addr_t)&base->hcfg);
	sys_write32(hfir, (mem_addr_t)&base->hfir);

	LOG_DBG("Timings: speed=%u, phy_clk=%uMHz, fslspclk=%u, frint=%u",
		usb_dwc2_get_hprt_prtspd(hprt),
		phy_clock_mhz,
		fslspclk,
		frint);
}

static inline int dwc2_core_init_host_gusbcfg(const struct device *dev)
{
	struct uhc_dwc2_data *const data = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint32_t gusbcfg = sys_read32((mem_addr_t)&base->gusbcfg);
	uint32_t ghwcfg2 = sys_read32((mem_addr_t)&base->ghwcfg2);
	uint32_t ghwcfg3 = sys_read32((mem_addr_t)&base->ghwcfg3);
	uint32_t ghwcfg4 = sys_read32((mem_addr_t)&base->ghwcfg4);
	const k_timepoint_t timepoint = sys_timepoint_calc(K_MSEC(100));

	/* Force host mode as we do not support mode changes yet */
	gusbcfg |= USB_DWC2_GUSBCFG_FORCEHSTMODE;
	sys_write32(gusbcfg, (mem_addr_t)&base->gusbcfg);

	/* Wait until core is in host mode */
	while ((sys_read32((mem_addr_t)&base->gintsts) & USB_DWC2_GINTSTS_CURMOD) == 0) {
		k_busy_wait(1);

		if (sys_timepoint_expired(timepoint)) {
			LOG_ERR("Wait for Host mode timeout, GINTSTS 0x%08x",
				sys_read32((mem_addr_t)&base->gintsts));
			return -ETIMEDOUT;
		}
	}

	/* Store the actual number of channels */
	data->numhstchnl = usb_dwc2_get_ghwcfg2_numhstchnl(ghwcfg2) + 1;
	LOG_DBG("Number of Host Channels %u", data->numhstchnl);
	if (data->numhstchnl > MAX_CHANNELS) {
		return -EIO;
	}

	data->max_pktcnt = GHWCFG3_PKTCOUNT(usb_dwc2_get_ghwcfg3_pktsizewidth(ghwcfg3));
	data->max_xfersize = GHWCFG3_XFERSIZE(usb_dwc2_get_ghwcfg3_xfersizewidth(ghwcfg3));
	LOG_DBG("Max packet count %u, Max transfer size %u",
		data->max_pktcnt, data->max_xfersize);

	if (usb_dwc2_get_ghwcfg2_hsphytype(ghwcfg2) == USB_DWC2_GHWCFG2_HSPHYTYPE_NO_HS) {
		/* Select FS PHY */
		LOG_DBG("Fullspeed PHY init");
		sys_set_bits((mem_addr_t)&base->gusbcfg, USB_DWC2_GUSBCFG_PHYSEL_USB11);
	} else {
		/* Deselect FS PHY */
		gusbcfg &= ~USB_DWC2_GUSBCFG_PHYSEL_USB11;

		if (usb_dwc2_get_ghwcfg2_hsphytype(ghwcfg2) == USB_DWC2_GHWCFG2_HSPHYTYPE_ULPI) {
			LOG_DBG("Highspeed ULPI PHY init");
			/* Select ULPI PHY */
			gusbcfg |= USB_DWC2_GUSBCFG_ULPI_UTMI_SEL_ULPI;
			/* ULPI is always 8-bit interface */
			gusbcfg &= ~USB_DWC2_GUSBCFG_PHYIF_16_BIT;
			/* ULPI select single data rate */
			gusbcfg &= ~USB_DWC2_GUSBCFG_DDR_DOUBLE;
			/* Default internal VBUS Indicator and Drive */
			gusbcfg &= ~(USB_DWC2_GUSBCFG_ULPIEVBUSD | USB_DWC2_GUSBCFG_ULPIEVBUSI);
			/* Disable FS/LS ULPI and Suspend mode */
			gusbcfg &= ~(USB_DWC2_GUSBCFG_ULPIFSLS | USB_DWC2_GUSBCFG_ULPICLK_SUSM);
		} else {
			LOG_DBG("Highspeed UTMI+ PHY init");
			/* Select UTMI+ PHY */
			gusbcfg &= ~USB_DWC2_GUSBCFG_ULPI_UTMI_SEL_ULPI;
			/* Set 16-bit interface if supported */
			if (usb_dwc2_get_ghwcfg4_phydatawidth(ghwcfg4)) {
				gusbcfg |= USB_DWC2_GUSBCFG_PHYIF_16_BIT;
			} else {
				gusbcfg &= ~USB_DWC2_GUSBCFG_PHYIF_16_BIT;
			}
		}

		sys_write32(gusbcfg, (mem_addr_t)&base->gusbcfg);
	}

	return 0;
}

static inline int dwc2_core_init_gahbcfg(const struct device *dev)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint32_t ghwcfg2;
	uint32_t gahbcfg;

	/* Disable Global Interrupt */
	sys_clear_bits((mem_addr_t)&base->gahbcfg, USB_DWC2_GAHBCFG_GLBINTRMASK);

	/* Configure AHB */
	gahbcfg = sys_read32((mem_addr_t)&base->gahbcfg);
	gahbcfg &= ~USB_DWC2_GAHBCFG_HBSTLEN_MASK;
	gahbcfg |= usb_dwc2_set_gahbcfg_hbstlen(USB_DWC2_GAHBCFG_HBSTLEN_INCR16);
	sys_write32(gahbcfg, (mem_addr_t)&base->gahbcfg);

	ghwcfg2 = sys_read32((mem_addr_t)&base->ghwcfg2);
	if (usb_dwc2_get_ghwcfg2_otgarch(ghwcfg2) == USB_DWC2_GHWCFG2_OTGARCH_INTERNALDMA) {
		sys_set_bits((mem_addr_t)&base->gahbcfg, USB_DWC2_GAHBCFG_DMAEN);
	} else {
		/* TODO: Implement Slave mode */
		LOG_ERR("DMA isn't supported by the hardware");
		return -ENXIO;
	}

	/* Enable Global Interrupt */
	sys_set_bits((mem_addr_t)&base->gahbcfg, USB_DWC2_GAHBCFG_GLBINTRMASK);
	return 0;
}

static int dwc2_core_soft_reset(const struct device *dev)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	mem_addr_t grstctl_reg = (mem_addr_t)&base->grstctl;
	mem_addr_t gsnpsid_reg = (mem_addr_t)&base->gsnpsid;
	k_timepoint_t timepoint;
	uint32_t gsnpsid;
	uint32_t grstctl;
	uint32_t gsnpsid_rev;

	/* Check AHB master idle state before starting reset */
	timepoint = sys_timepoint_calc(K_MSEC(100));
	while (!(sys_read32(grstctl_reg) & USB_DWC2_GRSTCTL_AHBIDLE)) {
		k_busy_wait(1);

		if (sys_timepoint_expired(timepoint)) {
			LOG_ERR("Wait for AHB idle timeout, GRSTCTL 0x%08x",
				sys_read32(grstctl_reg));
			return -ETIMEDOUT;
		}
	}

	/*
	 * Load GSNPSID before reset. On some cores it may not be readable
	 * after reset is asserted.
	 */
	gsnpsid = sys_read32(gsnpsid_reg);
	gsnpsid_rev = usb_dwc2_get_gsnpsid_rev(gsnpsid);

	/* Apply Core Soft Reset */
	sys_set_bits(grstctl_reg, USB_DWC2_GRSTCTL_CSFTRST);

	if (gsnpsid_rev < usb_dwc2_get_gsnpsid_rev(USB_DWC2_GSNPSID_REV_4_20A)) {
		/*
		 * Before v4.20a, CSFTRST is self-clearing.
		 * Wait until hardware clears it.
		 */
		timepoint = sys_timepoint_calc(K_MSEC(100));
		while (sys_read32(grstctl_reg) & USB_DWC2_GRSTCTL_CSFTRST) {
			k_busy_wait(1);

			if (sys_timepoint_expired(timepoint)) {
				LOG_ERR("Wait for CSR clear timeout, GRSTCTL 0x%08x",
					sys_read32(grstctl_reg));
				return -ETIMEDOUT;
			}

			if (uhc_dwc2_quirk_is_phy_clk_off(dev)) {
				LOG_ERR("Core soft reset stuck, PHY clock is off");
				return -EIO;
			}
		}

		/* Hardware requires at least 3 PHY clocks after CSFTRST clears. */
		k_busy_wait(1);
	} else {
		/*
		 * From v4.20a, CSFTRST is write-only/reset-controlled.
		 * Wait for CSFTRSTDONE, then clear it.
		 */
		timepoint = sys_timepoint_calc(K_MSEC(100));
		while (!(sys_read32(grstctl_reg) & USB_DWC2_GRSTCTL_CSFTRSTDONE)) {
			k_busy_wait(1);

			if (sys_timepoint_expired(timepoint)) {
				LOG_ERR("Wait for CSR done timeout, GRSTCTL 0x%08x",
					sys_read32(grstctl_reg));
				return -ETIMEDOUT;
			}

			if (uhc_dwc2_quirk_is_phy_clk_off(dev)) {
				LOG_ERR("Core soft reset stuck, PHY clock is off");
				return -EIO;
			}
		}

		/* Clear CSFTRST, and write 1 to CSFTRSTDONE to clear the done indication. */
		grstctl = sys_read32(grstctl_reg);
		grstctl &= ~USB_DWC2_GRSTCTL_CSFTRST;
		grstctl |= USB_DWC2_GRSTCTL_CSFTRSTDONE;
		sys_write32(grstctl, grstctl_reg);
	}

	/* Wait for AHB master idle again after reset */
	timepoint = sys_timepoint_calc(K_MSEC(100));
	while (!(sys_read32(grstctl_reg) & USB_DWC2_GRSTCTL_AHBIDLE)) {
		k_busy_wait(1);

		if (sys_timepoint_expired(timepoint)) {
			LOG_ERR("Wait for AHB idle after reset timeout, GRSTCTL 0x%08x",
				sys_read32(grstctl_reg));
			return -ETIMEDOUT;
		}
	}

	LOG_DBG("DWC2 core reset done");

	return 0;
}

static int dwc2_set_fifo_sizes(struct usb_dwc2_reg *const base)
{
	const uint32_t ghwcfg2 = sys_read32((mem_addr_t)&base->ghwcfg2);
	const uint32_t ghwcfg3 = sys_read32((mem_addr_t)&base->ghwcfg3);
	const uint32_t hprt = sys_read32((mem_addr_t)&base->hprt);
	/* The TX FIFOs and the shared RX FIFO each have to hold a whole packet,
	 * whose size depends on the speed the port came up at. A receive FIFO
	 * sized for a smaller packet cannot absorb back-to-back IN packets and
	 * overruns under a sustained stream.
	 */
	const bool high_speed = usb_dwc2_get_hprt_prtspd(hprt) == USB_DWC2_HPRT_PRTSPD_HIGH;
	const uint32_t largest = (high_speed ? EPSIZE_BULK_HS : EPSIZE_BULK_FS) / 4;
	const uint32_t nptx_largest = largest;
	const uint32_t ptx_largest = largest;
	const uint32_t dfifodepth = FIELD_GET(USB_DWC2_GHWCFG3_DFIFODEPTH_MASK, ghwcfg3);
	const uint32_t numhstchnl = FIELD_GET(USB_DWC2_GHWCFG2_NUMHSTCHNL_MASK, ghwcfg2);
	uint32_t fifo_available = dfifodepth - (numhstchnl + 1);
	const uint16_t fifo_nptxfdep = 2 * nptx_largest;
	const uint16_t fifo_rxfsiz = 2 * (ptx_largest + 2) + numhstchnl + 1;
	const uint16_t fifo_ptxfsiz = fifo_available - (fifo_nptxfdep + fifo_rxfsiz);
	uint32_t gdfifocfg;
	uint32_t grxfsiz;
	uint32_t gnptxfsiz;
	uint32_t hptxfsiz;
	int ret;

	LOG_DBG("Setting FIFO sizes: top=%u, nptx=%u, rx=%u, ptx=%u",
		fifo_available * 4, fifo_nptxfdep * 4, fifo_rxfsiz * 4, fifo_ptxfsiz * 4);

	/* FIFO config */
	gdfifocfg = usb_dwc2_set_gdfifocfg_epinfobaseaddr(fifo_available);
	gdfifocfg |= usb_dwc2_set_gdfifocfg_gdfifocfg(fifo_available);
	sys_write32(gdfifocfg, (mem_addr_t)&base->gdfifocfg);

	/* RX FIFO size */
	fifo_available -= fifo_rxfsiz;
	grxfsiz = usb_dwc2_set_grxfsiz(fifo_rxfsiz);
	sys_write32(grxfsiz, (mem_addr_t)&base->grxfsiz);

	/* Non-periodic TX FIFO size */
	fifo_available -= fifo_nptxfdep;
	gnptxfsiz = usb_dwc2_set_gnptxfsiz_nptxfdep(fifo_nptxfdep);
	gnptxfsiz |= usb_dwc2_set_gnptxfsiz_nptxfstaddr(fifo_available);
	sys_write32(gnptxfsiz, (mem_addr_t)&base->gnptxfsiz);

	/* Periodic TX FIFO size */
	fifo_available -= fifo_ptxfsiz;
	hptxfsiz = usb_dwc2_set_hptxfsiz_ptxfsize(fifo_ptxfsiz);
	hptxfsiz |= fifo_available;
	sys_write32(hptxfsiz, (mem_addr_t)&base->hptxfsiz);

	/* Flush TX and RX FIFOs */
	ret = dwc2_flush_tx_fifo(base, MAX_CHANNELS);
	if (ret != 0) {
		return ret;
	}

	return dwc2_flush_rx_fifo(base);
}

static void port_debounce_lock(const struct device *dev)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);

	/* Disable connection and disconnection interrupts to prevent spurious events */
	sys_clear_bits((mem_addr_t)&base->gintmsk, USB_DWC2_GINTSTS_PRTINT |
						USB_DWC2_GINTSTS_DISCONNINT);
	/* Set the debounce lock flag */
	priv->debouncing = true;
}

static void port_debounce_unlock(const struct device *dev)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);

	/* Clear the flag */
	priv->debouncing = false;
	/* Clear Connection and disconnection interrupt in case it triggered again */
	sys_set_bits((mem_addr_t)&base->gintsts, USB_DWC2_GINTSTS_DISCONNINT);
	/* Clear the PRTCONNDET interrupt by writing 1 to the corresponding bit (W1C logic) */
	sys_set_bits((mem_addr_t)&base->hprt, USB_DWC2_HPRT_PRTCONNDET);
	/* Re-enable the HPRT (connection) and disconnection interrupts */
	sys_set_bits((mem_addr_t)&base->gintmsk, USB_DWC2_GINTSTS_PRTINT |
						USB_DWC2_GINTSTS_DISCONNINT);
}

static int port_reset(const struct device *dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	int ret;

	/* A bus reset returns every endpoint behind the port to DATA0 */
	memset(priv->ch_data, 0, sizeof(priv->ch_data));

	/* Reset the port */
	dwc2_set_reset(base, true);

	/* Hold the bus in the reset state */
	uhc_unlock_internal(dev);

	k_msleep(RESET_HOLD_MS);

	uhc_lock_internal(dev, K_FOREVER);

	/* Return the bus to the idle state. Port enabled event should occur */
	dwc2_set_reset(base, false);

	/* Give 10 ms to the port to become enabled */
	ret = k_sem_take(&priv->sem_port_enabled, K_MSEC(10));
	if (ret != 0) {
		/* Port didn't change its state to ENABLED */
		LOG_ERR("Port wasn't enabled after reset");
		return ret;
	}

	/* Give the device some extra time to recover after port reset */
	uhc_unlock_internal(dev);

	k_msleep(RESET_RECOVERY_MS);

	uhc_lock_internal(dev, K_FOREVER);

	/* FIFO */
	ret = dwc2_set_fifo_sizes(base);
	if (ret != 0) {
		LOG_ERR("Unable to set FIFO sizes");
		return ret;
	}

	/* Enable periodic scheduling */
	sys_set_bits((mem_addr_t)&base->hcfg, USB_DWC2_HCFG_PERSCHEDENA);

	return 0;
}

static int port_suspend(const struct device *const dev)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint32_t hprt;

	hprt = sys_read32((mem_addr_t)&base->hprt);
	if (hprt & USB_DWC2_HPRT_PRTSUSP) {
		return -EALREADY;
	}

	hprt |= USB_DWC2_HPRT_PRTSUSP;
	hprt &= ~(USB_DWC2_HPRT_W1C_MSK | USB_DWC2_HPRT_PRTRES);
	sys_write32(hprt, (mem_addr_t)&base->hprt);

	/* Host stops transmitting packets and device operating at High-Speed
	 * has 3.125 ms (TWTREV) to revert to Full-Speed. Controller seems to
	 * set PrtSusp to 1 around 1 ms later. There is no interrupt we can
	 * wait on here, so just do initial 5 ms wait followed by 1 ms polls.
	 */
	k_msleep(5);

	for (int i = 0; i < 10; i++) {
		hprt = sys_read32((mem_addr_t)&base->hprt);
		if (hprt & USB_DWC2_HPRT_PRTSUSP) {
			uhc_submit_event(dev, UHC_EVT_SUSPENDED, 0);
			return 0;
		}

		k_msleep(1);
	}

	return -ETIMEDOUT;
}

static int port_resume(const struct device *const dev)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	enum uhc_event_type type;
	uint32_t hprt;
	int ret;

	hprt = sys_read32((mem_addr_t)&base->hprt);

	if (!(hprt & USB_DWC2_HPRT_PRTSUSP)) {
		if (!(hprt & USB_DWC2_HPRT_PRTRES)) {
			/* Port is not suspended, nothing to do here. */
			return 0;
		}

		/* Remote Wakeup - Resume signaling started by core */
		type = UHC_EVT_RWUP;
	} else {
		/* Start driving Resume signaling */
		hprt &= ~(USB_DWC2_HPRT_PRTSUSP | USB_DWC2_HPRT_W1C_MSK);
		hprt |= USB_DWC2_HPRT_PRTRES;
		sys_write32(hprt, (mem_addr_t)&base->hprt);

		type = UHC_EVT_RESUMED;
	}

	k_msleep(CONFIG_UHC_DWC2_RESUME_DURATION_MS);

	hprt = sys_read32((mem_addr_t)&base->hprt);
	if (hprt & USB_DWC2_HPRT_PRTSUSP) {
		ret = -EIO;

		/* PRTSUSP is W1S, do not set Suspend */
		hprt &= ~USB_DWC2_HPRT_PRTSUSP;
	} else {
		/* Resume succeeded */
		ret = 0;
	}

	uhc_submit_event(dev, type, 0);

	/* Stop driving resume */
	hprt &= ~(USB_DWC2_HPRT_PRTRES | USB_DWC2_HPRT_W1C_MSK);
	sys_write32(hprt, (mem_addr_t)&base->hprt);

	return ret;
}

static inline void ch_process_control(const struct device *dev,
				      struct uhc_dwc2_channel *const ch)
{
	struct uhc_transfer *const xfer = ch->xfer;
	const struct usb_setup_packet *setup = (const struct usb_setup_packet *)xfer->setup_pkt;
	bool next_dir_is_in;
	uint16_t size = 0;
	uint32_t pkt_cnt;
	mem_addr_t dma_addr = 0;
	uint32_t hcchar;
	uint32_t hctsiz;
	uint16_t remaining;
	uint16_t actual_len;

	if (xfer->stage == UHC_CONTROL_STAGE_SETUP) {
		/* Just finished UHC_CONTROL_STAGE_SETUP */
		if (setup->wLength == 0) {
			/* No data stage. Go straight to status */
			next_dir_is_in = true;
			xfer->stage = UHC_CONTROL_STAGE_STATUS;
		} else {
			/* Data stage is present, go to data stage */
			next_dir_is_in = usb_reqtype_is_to_host(setup);
			xfer->stage = UHC_CONTROL_STAGE_DATA;

			/*
			 * NOTE: Sizes
			 * for IN - wLength and net_buf_tailroom(xfer->buf)
			 * for OUT - xfer->buf->len
			 */
			if (next_dir_is_in) {
				size = sys_le16_to_cpu(setup->wLength);

				LOG_DBG("Control DATA IN prog=%u, tailroom=%zu",
					size, net_buf_tailroom(xfer->buf));

				dma_addr = (mem_addr_t)(net_buf_tail(xfer->buf));
			} else {
				size = xfer->buf->len;

				LOG_DBG("Control DATA OUT len=%u, tailroom=%zu",
					xfer->buf->len, net_buf_tailroom(xfer->buf));

				LOG_HEXDUMP_DBG(xfer->buf->data, xfer->buf->len,
						"Control DATA OUT:");

				dma_addr = (mem_addr_t)(xfer->buf->data);
			}
		}
	} else {
		/* Finished UHC_CONTROL_STAGE_DATA */
		hctsiz = sys_read32((mem_addr_t)&ch->regs->hctsiz);
		remaining = usb_dwc2_get_hctsiz_xfersize(hctsiz);
		actual_len = ch->length - remaining;

		if (usb_reqtype_is_to_host(setup)) {
			sys_cache_data_invd_range(net_buf_tail(xfer->buf), actual_len);
			net_buf_add(xfer->buf, actual_len);

			LOG_DBG("Control DATA IN completed, prog=%u, rem=%u, act=%u, tailroom=%zu",
				ch->length,
				remaining,
				actual_len,
				net_buf_tailroom(xfer->buf));

			LOG_HEXDUMP_DBG(xfer->buf->data, xfer->buf->len, "Control DATA IN:");
		} else {
			LOG_DBG("Control DATA OUT completed, prog=%u, rem=%u, act=%u",
				ch->length, remaining, actual_len);
		}
		/* Status stage is always the opposite direction of data stage */
		next_dir_is_in = !usb_reqtype_is_to_host(setup);
		xfer->stage = UHC_CONTROL_STAGE_STATUS;
	}

	/* Calculate new packet count */
	pkt_cnt  = calc_packet_count(size, xfer->mps);

	if (next_dir_is_in) {
		sys_set_bits((mem_addr_t)&ch->regs->hcchar, USB_DWC2_HCCHAR_EPDIR);
	} else {
		sys_clear_bits((mem_addr_t)&ch->regs->hcchar, USB_DWC2_HCCHAR_EPDIR);
	}

	hctsiz = usb_dwc2_set_hctsiz_pid(USB_DWC2_HCTSIZ_PID_DATA1) |
		usb_dwc2_set_hctsiz_pktcnt(pkt_cnt) |
		usb_dwc2_set_hctsiz_xfersize(size);

	if (dma_addr != 0 && size > 0) {
		if (next_dir_is_in) {
			sys_cache_data_invd_range((void *)dma_addr, size);
		} else {
			sys_cache_data_flush_range((void *)dma_addr, size);
		}
	}

	uhc_dwc2_quirk_dma_addr_xlate(dev, &dma_addr);
	sys_write32(hctsiz, (mem_addr_t)&ch->regs->hctsiz);
	sys_write32((uint32_t)dma_addr, (mem_addr_t)&ch->regs->hcdma);

	/* TODO: Configure split transaction if needed */

	hcchar = sys_read32((mem_addr_t)&ch->regs->hcchar);
	hcchar |= USB_DWC2_HCCHAR_CHENA;
	hcchar &= ~USB_DWC2_HCCHAR_CHDIS;
	sys_write32(hcchar, (mem_addr_t)&ch->regs->hcchar);
}

static bool xfer_is_done(const struct uhc_transfer *xfer)
{
	return xfer->type != USB_EP_TYPE_CONTROL ||
	       xfer->stage == UHC_CONTROL_STAGE_STATUS;
}

static uint32_t ch_handle_xfer_complete(const struct device *dev,
					struct uhc_dwc2_channel *const ch,
					const uint32_t ch_events)
{
	if ((ch_events & BIT(UHC_DWC2_CHANNEL_EVENT_CPLT)) && !xfer_is_done(ch->xfer)) {
		ch_process_control(dev, ch);
		return 0;
	}

	return ch_events;
}

static uint32_t ch_handle_in_bulk_control(const struct device *dev,
					  struct uhc_dwc2_channel *const ch,
					  uint32_t hcint)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	uint32_t ch_events = 0;

	if (hcint & USB_DWC2_HCINT_CHHLTD) {
		if (hcint & (USB_DWC2_HCINT_XFERCOMPL | USB_DWC2_HCINT_STALL |
			     USB_DWC2_HCINT_BBLERR)) {
			/* Transfer completed, STALLed or Babble Error */
			ch->error_count = 0;
			/* TODO: Mask ACK */

			if (hcint & USB_DWC2_HCINT_XFERCOMPL) {
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_CPLT);
			} else if (hcint & USB_DWC2_HCINT_STALL) {
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_STALL);
			} else {
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_ERROR);
			}
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
		} else if (hcint & USB_DWC2_HCINT_XACTERR) {
			ch->error_count++;
			if (ch->error_count >= 3) {
				LOG_ERR("IN channel%d error retry limit, HCINT 0x%08x",
					ch->index, hcint);
				ch_events |= BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_ERROR);
			} else {
				/* Only consecutive errors count, the next handshake resets */
				sys_set_bits((mem_addr_t)&ch->regs->hcintmsk,
					     USB_DWC2_HCINT_ACK | USB_DWC2_HCINT_NAK);
				LOG_DBG("IN channel%d error, HCINT 0x%08x, retry %u",
					ch->index, hcint, ch->error_count);
				ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REINIT);
				ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REWIND);
			}
		} else if ((hcint & USB_DWC2_HCINT_DTGERR) && ch->xfer->type == USB_EP_TYPE_BULK) {
			/* The core acknowledged and dropped a repeated packet */
			ch->error_count = 0U;
			LOG_DBG("IN channel%d toggle error, HCINT 0x%08x", ch->index, hcint);
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REINIT);
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REWIND);
		} else if (ch->halt_park) {
			/* Halted on a NAK, the channel goes to a waiting transfer */
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_PARK);
		} else {
			/* The channel halted without reporting a reason. Fail the
			 * transfer instead of leaving the caller waiting.
			 */
			LOG_ERR("IN channel%d halted, HCINT 0x%08x", ch->index, hcint);
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
			ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_ERROR);
		}
	} else if ((hcint & USB_DWC2_HCINT_NAK) && ch->xfer->type == USB_EP_TYPE_BULK) {
		/*
		 * NAK is unmasked after a transaction error, and while transfers
		 * wait for a channel (see submit_pending()): if they still do, halt
		 * the channel and give it to one of them. The core retries a NAKed
		 * bulk IN by itself.
		 */
		sys_clear_bits((mem_addr_t)&ch->regs->hcintmsk,
			       USB_DWC2_HCINT_ACK | USB_DWC2_HCINT_NAK);
		ch->error_count = 0;
		if (atomic_get(&priv->waiting) && !ch->halt_park) {
			ch->halt_park = true;
			sys_set_bits((mem_addr_t)&ch->regs->hcchar,
				     USB_DWC2_HCCHAR_CHENA | USB_DWC2_HCCHAR_CHDIS);
		}
	} else if (hcint & (USB_DWC2_HCINT_ACK | USB_DWC2_HCINT_NAK | USB_DWC2_HCINT_DTGERR)) {
		ch->error_count = 0;
		sys_clear_bits((mem_addr_t)&ch->regs->hcintmsk,
			       USB_DWC2_HCINT_ACK | USB_DWC2_HCINT_NAK);
	} else {
		/* TODO: Add handling for other cases */
		LOG_WRN("IN not halted, unhandled HCINT 0x%08x", hcint);
	}

	return ch_handle_xfer_complete(dev, ch, ch_events);
}

static inline uint32_t ch_handle_out_bulk_control(const struct device *dev,
						  struct uhc_dwc2_channel *const ch,
						  uint32_t hcint)
{
	uint32_t ch_events = 0;

	if (hcint & USB_DWC2_HCINT_CHHLTD) {
		if (hcint & (USB_DWC2_HCINT_XFERCOMPL | USB_DWC2_HCINT_STALL)) {
			/* Transfer completed or STALLed*/
			ch->error_count = 1;
			/* TODO: Mask ACK */

			if (hcint & USB_DWC2_HCINT_XFERCOMPL) {
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_CPLT);
			} else {
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_STALL);
			}
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
		} else if (hcint & USB_DWC2_HCINT_XACTERR) {
			/* Transfer Error */
			if (hcint & (USB_DWC2_HCINT_NAK | USB_DWC2_HCINT_NYET |
				     USB_DWC2_HCINT_ACK)) {
				ch->error_count = 1;
				LOG_DBG("OUT channel%d NAK/NYET/ACK, HCINT 0x%08x, reint/rewind",
						ch->index, hcint);
				ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REINIT);
				ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REWIND);
			} else {
				ch->error_count++;
				if (ch->error_count >= 3) {
					LOG_ERR("OUT channel%d error retry limit, HCINT 0x%08x",
						ch->index, hcint);
					ch_events |= BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
					ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_ERROR);
				} else {
					LOG_DBG("OUT channel%d error, HCINT 0x%08x, rewind %u",
						ch->index, hcint, ch->error_count);
					ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REINIT);
					ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REWIND);
				}
			}
		} else {
			/* The channel halted without reporting a reason. Fail the
			 * transfer instead of leaving the caller waiting.
			 */
			LOG_ERR("OUT channel%d halted, HCINT 0x%08x", ch->index, hcint);
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
			ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_ERROR);
		}
	} else if (hcint & USB_DWC2_HCINT_ACK) {
		ch->error_count = 1;
		/* TODO: Unmask ACK */
		LOG_WRN("OUT Acked");
	} else {
		/* TODO: Expand handling */
		LOG_WRN("OUT not halted, unhandled HCINT 0x%08x", hcint);
	}

	return ch_handle_xfer_complete(dev, ch, ch_events);
}

static uint32_t ch_handle_in_interrupt(struct uhc_dwc2_channel *const ch,
				       uint32_t hcint)
{
	uint32_t ch_events = 0;

	if (hcint & USB_DWC2_HCINT_CHHLTD) {
		if (hcint & (USB_DWC2_HCINT_XFERCOMPL | USB_DWC2_HCINT_STALL |
			     USB_DWC2_HCINT_BBLERR)) {
			/* Transfer completed, STALLed or Babble Error */
			ch->error_count = 0;
			/* TODO: Mask ACK */

			if (hcint & USB_DWC2_HCINT_XFERCOMPL) {
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_CPLT);
			} else if (hcint & USB_DWC2_HCINT_STALL) {
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_STALL);
			} else {
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_ERROR);
			}
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
		} else if (hcint & USB_DWC2_HCINT_XACTERR) {
			ch->error_count++;
			if (ch->error_count >= 3) {
				LOG_ERR("IN channel%d error retry limit, HCINT 0x%08x",
					ch->index, hcint);
				ch_events |= BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
				ch_events |= BIT(UHC_DWC2_CHANNEL_EVENT_ERROR);
			} else {
				/* TODO: Unmask ACK, NAK, DTGERR */
				LOG_DBG("IN channel%d error, HCINT 0x%08x, retry %u",
					ch->index, hcint, ch->error_count);
				ch_events |= BIT(UHC_DWC2_CHANNEL_DO_REINIT);
			}
		} else if (hcint & (USB_DWC2_HCINT_NAK | USB_DWC2_HCINT_FRMOVRUN)) {
			/* Channel NAKed */
			ch->error_count = 0;
			/* TODO: Optimize by handling transfer with bInterval=1 immediately */
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_WAIT_SOF);
		} else if (hcint & USB_DWC2_HCINT_DTGERR) {
			/*
			 * The core acknowledged and dropped a repeated packet. Take
			 * the toggle it now expects and poll at the next interval.
			 */
			ch->error_count = 0U;
			ch->data->next_pid =
				usb_dwc2_get_hctsiz_pid(sys_read32((mem_addr_t)&ch->regs->hctsiz));
			LOG_DBG("IN channel%d toggle error, next_pid=%u", ch->index,
				ch->data->next_pid);
			ch_events |= BIT(UHC_DWC2_CHANNEL_DO_WAIT_SOF);
		} else {
			/* TODO: Add handling for other cases */
			LOG_WRN("IN halted, unhandled HCINT 0x%08x", hcint);
		}
	} else if (hcint & (USB_DWC2_HCINT_ACK | USB_DWC2_HCINT_NAK | USB_DWC2_HCINT_DTGERR)) {
		ch->error_count = 0;
		/* TODO: Mask ACK, NAK, DTGERR */
		LOG_WRN("ACK, NAK or DTG Error");
	} else {
		/* TODO: Add handling for other cases */
		LOG_WRN("IN not halted, unhandled HCINT 0x%08x", hcint);
	}

	return ch_events;
}

static uint32_t ch_handle_irq_events(const struct device *dev,
				     struct uhc_dwc2_channel *const ch)
{
	struct uhc_transfer *const xfer = ch->xfer;
	uint32_t ch_events;
	uint32_t hcint;

	hcint = sys_read32((mem_addr_t)&ch->regs->hcint);
	sys_write32(hcint, (mem_addr_t)&ch->regs->hcint);

	LOG_DBG("HCINT 0x%08x", hcint);

	if (ch->halt_cancel) {
		/* A halt was initiated to cancel this transfer. */
		if (hcint & USB_DWC2_HCINT_CHHLTD) {
			return BIT(UHC_DWC2_CHANNEL_EVENT_CANCELLED) |
			       BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
		}

		return 0U;
	}

	if ((hcint & USB_DWC2_HCINT_CPLT_BITS) != 0U ||
	    ch->hcint_cplt_pending != 0) {
		/*
		 * Completion bits might come earlier, than channel halted interrupt.
		 * Save the hcint complete mask as pending and wait for channel halted.
		 */
		if ((hcint & USB_DWC2_HCINT_CHHLTD) == 0U) {
			/* Channel not halted yet, wait for channel halted */
			ch->hcint_cplt_pending |= hcint & USB_DWC2_HCINT_CPLT_BITS;
			return 0U;
		}

		/* Channel halted, restore pending bits */
		hcint |= ch->hcint_cplt_pending;
		ch->hcint_cplt_pending = 0U;
	}

	if (xfer->type == USB_EP_TYPE_BULK || xfer->type == USB_EP_TYPE_CONTROL) {
		/* Bulk & Control */
		if (USB_EP_DIR_IS_IN(xfer->ep)) {
			ch_events = ch_handle_in_bulk_control(dev, ch, hcint);
		} else {
			ch_events = ch_handle_out_bulk_control(dev, ch, hcint);
		}
	} else if (xfer->type == USB_EP_TYPE_INTERRUPT) {
		if (USB_EP_DIR_IS_IN(xfer->ep)) {
			ch_events = ch_handle_in_interrupt(ch, hcint);
		} else {
			LOG_ERR("Interrupt OUT isn't supported yet");
			ch_events = BIT(UHC_DWC2_CHANNEL_EVENT_ERROR) |
				    BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
		}
	} else {
		LOG_ERR("Unhandled transfer type %u, HCINT 0x%08x", xfer->type, hcint);
		ch_events = BIT(UHC_DWC2_CHANNEL_EVENT_ERROR) |
			    BIT(UHC_DWC2_CHANNEL_DO_RELEASE);
	}

	return ch_events;
}

static inline bool port_debounce(const struct device *dev, const enum uhc_dwc2_event event)
{
	const bool want_connected = (event == UHC_DWC2_EVENT_PORT_CONNECTION);
	struct usb_dwc2_reg *base = uhc_dwc2_get_base(dev);
	bool connected;

	/* Perform the debounce delay outside of the global lock */
	uhc_unlock_internal(dev);

	k_msleep(DEBOUNCE_DELAY_MS);

	uhc_lock_internal(dev, K_FOREVER);

	connected = ((sys_read32((mem_addr_t)&base->hprt) & USB_DWC2_HPRT_PRTCONNSTS) != 0);
	port_debounce_unlock(dev);

	/* True if stable state matches the event */
	return connected == want_connected;
}

static inline void port_enable(const struct device *dev)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);

	sys_clear_bits((mem_addr_t)&base->haintmsk, 0xFFFFFFFFUL);
	sys_set_bits((mem_addr_t)&base->gintmsk, USB_DWC2_GINTSTS_BITS);
	dwc2_set_power(base, true);
}

static inline void port_disable(const struct device *dev)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);

	sys_clear_bits((mem_addr_t)&base->haintmsk, 0xFFFFFFFFUL);
	sys_clear_bits((mem_addr_t)&base->gintmsk, USB_DWC2_GINTSTS_BITS);
	dwc2_set_power(base, false);
}

static inline int soft_reset(const struct device *dev)
{
	const struct uhc_dwc2_config *const config = dev->config;
	int ret;

	/* TODO: Check that port has no ongoing transfers */

	/* Disable Global IRQ */
	config->irq_disable_func(dev);

	/* Reset the core */
	ret = dwc2_core_soft_reset(dev);
	if (ret != 0) {
		LOG_ERR("Failed to perform soft reset: %d", ret);
		return ret;
	}

	/* Re-config after reset */
	dwc2_core_init_gahbcfg(dev);

	/* Enable Global IRQ */
	config->irq_enable_func(dev);

	return ret;
}

static int ch_claim(const struct device *const dev,
		    struct uhc_transfer *const xfer,
		    struct uhc_dwc2_channel **const ch_p)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct uhc_dwc2_channel_data *data;
	struct uhc_dwc2_channel *ch = NULL;

	/* A non-NULL xfer marks the channel as busy. Scan all channels:
	 * remember the first free one, but only after making sure the endpoint
	 * is not already in flight.
	 */
	for (uint8_t idx = 0; idx < priv->numhstchnl; idx++) {
		struct uhc_dwc2_channel *const cand = &priv->ch[idx];

		if (cand->xfer == NULL) {
			if (ch == NULL) {
				ch = cand;
			}
			continue;
		}

		if (cand->xfer->udev->addr == xfer->udev->addr &&
		    cand->xfer->ep == xfer->ep) {
			LOG_DBG("Endpoint 0x%02x on addr %u already busy",
				xfer->ep, xfer->udev->addr);
			return -EBUSY;
		}
	}

	if (ch == NULL) {
		LOG_DBG("No free channel for ep 0x%02x", xfer->ep);
		return -EBUSY;
	}

	data = ch_data_get(priv, xfer->udev->addr, xfer->ep);
	if (data == NULL) {
		LOG_ERR("No channel data slot for addr %u ep 0x%02x", xfer->udev->addr, xfer->ep);
		return -ENOMEM;
	}

	if (data->parked != NULL && data->parked != xfer) {
		LOG_DBG("Endpoint 0x%02x on addr %u has a parked transfer",
			xfer->ep, xfer->udev->addr);
		return -EBUSY;
	}

	LOG_DBG("Claimed channel%d for ep 0x%02x, xfer=%p, channel=%p",
		ch->index, xfer->ep, (void *)xfer, (void *)ch);

	ch->error_count = 0U;
	ch->hcint_cplt_pending = 0U;

	/* Save channel characteristics of the underlying channel */
	ch->xfer = xfer;
	ch->data = data;

	if (data->parked == xfer) {
		/* Back from ch_park(), the endpoint keeps its schedule */
		data->parked = NULL;
	} else {
		data->scheduled_frame = 0;
		data->periodic_started = false;
		data->periodic_scheduled = false;
	}

	priv->free_chs--;

	*ch_p = ch;

	return 0;
}

static int ch_configure(const struct device *const dev, struct uhc_dwc2_channel *const ch)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	struct uhc_transfer *const xfer = ch->xfer;
	struct usb_device *const udev = xfer->udev;
	uint32_t hcint;
	uint32_t hcintmsk;
	uint32_t hcchar;

	/* Clear the interrupt bits by writing them back */
	hcint = sys_read32((mem_addr_t)&ch->regs->hcint);
	sys_write32(hcint, (mem_addr_t)&ch->regs->hcint);

	/* Enable channel interrupt in the core */
	sys_set_bits((mem_addr_t)&base->haintmsk, BIT(ch->index));

	/* Nothing an earlier transfer unmasked (NAK) carries over */
	hcintmsk = 0U;

	/* Enable transfer complete and channel halted interrupts */
	hcintmsk |= USB_DWC2_HCINT_XFERCOMPL;
	hcintmsk |= USB_DWC2_HCINT_CHHLTD;
	/* Enable error interrupts */
	hcintmsk |= USB_DWC2_HCINT_ERRORS;
	hcintmsk |= USB_DWC2_HCINT_STALL;
	sys_write32(hcintmsk, (mem_addr_t)&ch->regs->hcintmsk);

	/* Configure the channel main properties */
	hcchar = usb_dwc2_set_hcchar_mps(xfer->mps);
	hcchar |= usb_dwc2_set_hcchar_epnum(USB_EP_GET_IDX(xfer->ep));
	hcchar |= usb_dwc2_set_hcchar_eptype(xfer->type);
	hcchar |= usb_dwc2_set_hcchar_ec(1UL /* TODO: ep_config->mult */);
	hcchar |= usb_dwc2_set_hcchar_devaddr(udev->addr);

	if (USB_EP_DIR_IS_IN(xfer->ep)) {
		hcchar |= USB_DWC2_HCCHAR_EPDIR;
	}

	if (false /* TODO: Support Hubs channel->ls_via_fs_hub */) {
		hcchar |= USB_DWC2_HCCHAR_LSPDDEV;
	}

	sys_write32(hcchar, (mem_addr_t)&ch->regs->hcchar);

	return 0;
}

/*
 * The core writes the PID of the next packet back to HCTSIZ when a channel
 * halts, zero length packets included. Control transfers derive their PID
 * from the stage instead.
 */
static void ch_save_toggle(struct uhc_dwc2_channel *const ch)
{
	uint32_t hctsiz;

	if (ch->xfer->type == USB_EP_TYPE_CONTROL) {
		return;
	}

	hctsiz = sys_read32((mem_addr_t)&ch->regs->hctsiz);
	ch->data->next_pid = usb_dwc2_get_hctsiz_pid(hctsiz);
}

static void ch_complete_data(const struct device *dev, struct uhc_dwc2_channel *const ch)
{
	struct uhc_transfer *const xfer = ch->xfer;
	uint32_t actual_len = ch->length;
	uint32_t hctsiz;
	uint32_t remaining;

	/* Add net buffer after IN stage */
	if (USB_EP_DIR_IS_IN(xfer->ep)) {
		hctsiz = sys_read32((mem_addr_t)&ch->regs->hctsiz);
		remaining = usb_dwc2_get_hctsiz_xfersize(hctsiz);

		/* Device may send a short packet, use the actual length */
		actual_len = ch->length - remaining;
		sys_cache_data_invd_range(net_buf_tail(xfer->buf), actual_len);
		net_buf_add(xfer->buf, actual_len);
	}

	ch_save_toggle(ch);

	LOG_DBG("Data on channel%u, prog=%u, act=%u, len=%u, mps=%u, next_pid=%u",
		ch->index, ch->length, actual_len, xfer->buf->len,
		xfer->mps, ch->data->next_pid);
}

/*
 * Restart a halted bulk transfer where the wire left off instead of from the
 * beginning. PKTCNT is only decremented for packets that completed their
 * transaction, and every packet but the last one of a transfer is maximum
 * sized, so it gives the amount of data the device has already seen.
 */
static void ch_rewind_bulk(struct uhc_dwc2_channel *const ch)
{
	struct uhc_transfer *const xfer = ch->xfer;
	uint32_t pkt_cnt;
	uint32_t remaining;
	uint32_t xfered;

	if (xfer->type != USB_EP_TYPE_BULK) {
		return;
	}

	pkt_cnt = calc_packet_count(ch->length, xfer->mps);
	remaining = usb_dwc2_get_hctsiz_pktcnt(sys_read32((mem_addr_t)&ch->regs->hctsiz));

	ch_save_toggle(ch);

	if (remaining > pkt_cnt) {
		LOG_ERR("Channel%u PKTCNT %u above programmed %u",
			ch->index, remaining, pkt_cnt);
		return;
	}

	xfered = MIN((pkt_cnt - remaining) * xfer->mps, ch->length);
	if (xfered == 0U) {
		return;
	}

	LOG_DBG("Rewind channel%u, xfered=%u of %u, next_pid=%u",
		ch->index, xfered, ch->length, ch->data->next_pid);

	if (USB_EP_DIR_IS_IN(xfer->ep)) {
		/* Keep what was received and resume into the tailroom */
		sys_cache_data_invd_range(net_buf_tail(xfer->buf), xfered);
		net_buf_add(xfer->buf, xfered);
	} else {
		net_buf_pull(xfer->buf, xfered);
	}
}

/*
 * Forget the state of an endpoint: back to DATA0 and no schedule. A slot that a
 * channel or a parked transfer is using keeps its place, the others are free
 * again.
 */
static void ch_data_forget(struct uhc_dwc2_data *const priv,
			   struct uhc_dwc2_channel_data *const data)
{
	bool in_use = data->parked != NULL;

	for (uint32_t idx = 0; idx < priv->numhstchnl; idx++) {
		if (priv->ch[idx].data == data) {
			in_use = true;
		}
	}

	if (in_use) {
		data->next_pid = USB_DWC2_HCTSIZ_PID_DATA0;
		return;
	}

	*data = (struct uhc_dwc2_channel_data) {0};
}

/*
 * A device returns every endpoint to DATA0 when it is configured, so the state
 * kept for its endpoints goes with it.
 */
static void ch_data_drop_device(struct uhc_dwc2_data *const priv, const uint8_t addr)
{
	for (uint8_t idx = 0; idx < ARRAY_SIZE(priv->ch_data); idx++) {
		struct uhc_dwc2_channel_data *data = &priv->ch_data[idx];

		if (data->used && data->addr == addr && USB_EP_GET_IDX(data->ep) != 0U) {
			ch_data_forget(priv, data);
		}
	}
}

/* Clearing a halt returns that endpoint to DATA0, halted or not (USB 2.0, 9.4.5) */
static void ch_data_drop_ep(struct uhc_dwc2_data *const priv, const uint8_t addr,
			    const uint8_t ep)
{
	if (USB_EP_GET_IDX(ep) == 0U) {
		return;
	}

	for (uint8_t idx = 0; idx < ARRAY_SIZE(priv->ch_data); idx++) {
		struct uhc_dwc2_channel_data *data = &priv->ch_data[idx];

		if (data->used && data->addr == addr && data->ep == ep) {
			ch_data_forget(priv, data);
		}
	}
}

/*
 * A device given an address takes over whatever state a device that had it
 * before left there: a device behind a hub goes without the controller knowing,
 * and its slots are freed here at the latest.
 */
static void ch_data_drop_address(struct uhc_dwc2_data *const priv, const uint8_t addr)
{
	for (uint8_t idx = 0; idx < ARRAY_SIZE(priv->ch_data); idx++) {
		struct uhc_dwc2_channel_data *data = &priv->ch_data[idx];

		if (data->used && data->addr == addr) {
			ch_data_forget(priv, data);
		}
	}
}

static void ch_complete(const struct device *dev, struct uhc_dwc2_channel *const ch)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct uhc_transfer *const xfer = ch->xfer;
	const struct usb_setup_packet *setup;

	switch (xfer->type) {
	case USB_EP_TYPE_CONTROL:
		/* Apply a delay if request was Set Address */
		setup = (const struct usb_setup_packet *)xfer->setup_pkt;
		if (setup->bRequest == USB_SREQ_SET_ADDRESS) {
			k_msleep(SET_ADDR_DELAY_MS);
			ch_data_drop_address(priv, (uint8_t)sys_le16_to_cpu(setup->wValue));
		}
		if (setup->bRequest == USB_SREQ_SET_CONFIGURATION &&
		    setup->RequestType.type == USB_REQTYPE_TYPE_STANDARD) {
			ch_data_drop_device(priv, xfer->udev->addr);
		}
		if (setup->bRequest == USB_SREQ_CLEAR_FEATURE &&
		    setup->RequestType.type == USB_REQTYPE_TYPE_STANDARD &&
		    setup->RequestType.recipient == USB_REQTYPE_RECIPIENT_ENDPOINT &&
		    sys_le16_to_cpu(setup->wValue) == USB_SFS_ENDPOINT_HALT) {
			ch_data_drop_ep(priv, xfer->udev->addr,
					(uint8_t)sys_le16_to_cpu(setup->wIndex));
		}
		break;
	case USB_EP_TYPE_BULK:
	case USB_EP_TYPE_INTERRUPT:
		ch_complete_data(dev, ch);
		break;
	default:
		/* Nothing special before release */
		break;
	}
}

/* Give the channel back, the state of its endpoint stays as it is */
static void ch_free(const struct device *dev, struct uhc_dwc2_channel *const ch)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);

	sys_clear_bits((mem_addr_t)&base->haintmsk, (1 << ch->index));

	/* Release channel */
	ch->xfer = NULL;
	ch->data = NULL;

	ch->halt_cancel = false;
	ch->halt_park = false;
	priv->free_chs++;

	LOG_DBG("Released channel%d", ch->index);
}

static void ch_release(const struct device *dev, struct uhc_dwc2_channel *const ch)
{
	ch->data->scheduled_frame = 0;
	ch->data->periodic_started = false;
	ch->data->periodic_scheduled = false;

	ch_free(dev, ch);
}

/*
 * Give the channel back while the endpoint has nothing to send. The transfer
 * stays queued, and the state of its endpoint keeps it first in line for the
 * endpoint and on schedule (see ch_claim()). The endpoint's transfers move to
 * the end of the queue, behind those of the other endpoints.
 */
static void ch_park(const struct device *dev, struct uhc_dwc2_channel *const ch)
{
	struct uhc_data *const data = dev->data;
	struct uhc_transfer *const xfer = ch->xfer;
	const uint8_t addr = xfer->udev->addr;
	const uint8_t ep = xfer->ep;
	struct uhc_transfer *tmp, *next;
	sys_dlist_t moved;

	LOG_DBG("Park ep 0x%02x on addr %u, channel%d", ep, addr, ch->index);

	ch->data->parked = xfer;
	ch_free(dev, ch);

	sys_dlist_init(&moved);
	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&data->ctrl_xfers, tmp, next, node) {
		if (tmp->udev->addr == addr && tmp->ep == ep) {
			sys_dlist_remove(&tmp->node);
			sys_dlist_append(&moved, &tmp->node);
		}
	}

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&moved, tmp, next, node) {
		sys_dlist_remove(&tmp->node);
		sys_dlist_append(&data->ctrl_xfers, &tmp->node);
	}
}

/* A transfer cancelled while parked: the next one of the endpoint starts afresh */
static void ch_data_unpark(struct uhc_dwc2_data *const priv,
			   const struct uhc_transfer *const xfer)
{
	for (uint8_t idx = 0; idx < ARRAY_SIZE(priv->ch_data); idx++) {
		struct uhc_dwc2_channel_data *data = &priv->ch_data[idx];

		if (data->used && data->parked == xfer) {
			data->parked = NULL;
			data->scheduled_frame = 0;
			data->periodic_started = false;
			data->periodic_scheduled = false;
		}
	}
}

/*
 * Initiate halting an enabled channel to cancel its transfer.
 *
 * Returns true if a halt was started and the CHHLTD interrupt is expected, or
 * false if the channel was not running and the caller must finish the
 * cancellation itself.
 */
static bool ch_halt_initiate(struct uhc_dwc2_channel *const ch)
{
	uint32_t hcchar;

	/* Halt already initiated for this channel */
	if (ch->halt_cancel) {
		return true;
	}

	/*
	 * Leave only Channel Halted enabled and clear any other pending
	 * channel interrupt, so a cancelled transfer's status bits cannot take
	 * effect.
	 */
	sys_write32(USB_DWC2_HCINT_CHHLTD, (mem_addr_t)&ch->regs->hcintmsk);
	sys_write32((uint32_t)~USB_DWC2_HCINT_CHHLTD, (mem_addr_t)&ch->regs->hcint);

	hcchar = sys_read32((mem_addr_t)&ch->regs->hcchar);
	if (!(hcchar & USB_DWC2_HCCHAR_CHENA)) {
		/* Channel is not running, no Channel Halted interrupt will be raised */
		return false;
	}

	ch->halt_cancel = true;

	hcchar |= USB_DWC2_HCCHAR_CHENA | USB_DWC2_HCCHAR_CHDIS;
	sys_write32(hcchar, (mem_addr_t)&ch->regs->hcchar);

	return true;
}

static void ch_start_control(const struct device *dev,
			     struct uhc_dwc2_channel *const ch)
{
	struct uhc_transfer *const xfer = ch->xfer;
	const struct usb_setup_packet *setup = (const struct usb_setup_packet *)xfer->setup_pkt;
	uint32_t pkt_cnt;
	mem_addr_t dma_addr = 0;
	uint32_t hctsiz;
	uint32_t hcint;
	uint32_t hcchar;

	xfer->stage = UHC_CONTROL_STAGE_SETUP;

	/* Save information about control transfer by analyzing the setup packet */
	ch->length = setup->wLength;

	/* Control stage is always OUT */
	sys_clear_bits((mem_addr_t)&ch->regs->hcchar, USB_DWC2_HCCHAR_EPDIR);

	pkt_cnt  = calc_packet_count(sizeof(struct usb_setup_packet), xfer->mps);
	hctsiz = usb_dwc2_set_hctsiz_pid(USB_DWC2_HCTSIZ_PID_SETUP) |
		usb_dwc2_set_hctsiz_pktcnt(pkt_cnt) |
		usb_dwc2_set_hctsiz_xfersize(sizeof(struct usb_setup_packet));

	LOG_HEXDUMP_DBG(setup, 8, "SETUP");

	dma_addr = (mem_addr_t)(xfer->setup_pkt);
	sys_cache_data_flush_range((void *)dma_addr, sizeof(struct usb_setup_packet));
	uhc_dwc2_quirk_dma_addr_xlate(dev, &dma_addr);

	sys_write32(hctsiz, (mem_addr_t)&ch->regs->hctsiz);
	sys_write32((uint32_t)dma_addr, (mem_addr_t)&ch->regs->hcdma);

	/* TODO: Do Split */

	hcint = sys_read32((mem_addr_t)&ch->regs->hcint);
	sys_write32(hcint, (mem_addr_t)&ch->regs->hcint);

	/* Start transfer */
	hcchar = sys_read32((mem_addr_t)&ch->regs->hcchar);
	hcchar |= USB_DWC2_HCCHAR_CHENA;
	hcchar &= ~USB_DWC2_HCCHAR_CHDIS;
	sys_write32(hcchar, (mem_addr_t)&ch->regs->hcchar);
}

static void ch_start_bulk(const struct device *dev,
			  struct uhc_dwc2_channel *const ch)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct uhc_transfer *const xfer = ch->xfer;
	mem_addr_t dma_addr = 0;
	uint32_t pkt_cnt;
	uint32_t hctsiz;
	uint32_t hcchar;

	/* TODO: Do split */

	if (USB_EP_DIR_IS_IN(xfer->ep)) {
		/* For IN, receive into the buffer tailroom */
		ch->length = net_buf_tailroom(xfer->buf);
		dma_addr = (mem_addr_t)(net_buf_tail(xfer->buf));

		LOG_DBG("BULK IN, tailroom=%u", ch->length);
	} else {
		/* For Out, data size is the size of the data in buffer */
		ch->length = xfer->buf->len;
		dma_addr = (mem_addr_t)(xfer->buf->data);

		LOG_HEXDUMP_DBG(xfer->buf->data, ch->length, "BULK OUT");
	}

	/* A transfer longer than the channel counters hold goes on in more runs */
	ch->length = MIN(ch->length, ROUND_DOWN(MIN(priv->max_xfersize,
						     priv->max_pktcnt * xfer->mps), xfer->mps));
	pkt_cnt = calc_packet_count(ch->length, xfer->mps);

	hctsiz = usb_dwc2_set_hctsiz_pid(ch->data->next_pid) |
		usb_dwc2_set_hctsiz_pktcnt(pkt_cnt) |
		usb_dwc2_set_hctsiz_xfersize(ch->length);

	if (ch->length > 0) {
		if (USB_EP_DIR_IS_IN(xfer->ep)) {
			sys_cache_data_invd_range((void *)dma_addr, ch->length);
		} else {
			sys_cache_data_flush_range((void *)dma_addr, ch->length);
		}
	}

	uhc_dwc2_quirk_dma_addr_xlate(dev, &dma_addr);
	sys_write32(hctsiz, (mem_addr_t)&ch->regs->hctsiz);
	sys_write32((uint32_t)dma_addr, (mem_addr_t)&ch->regs->hcdma);

	/* Start transfer */
	hcchar = sys_read32((mem_addr_t)&ch->regs->hcchar);
	hcchar |= USB_DWC2_HCCHAR_CHENA;
	hcchar &= ~USB_DWC2_HCCHAR_CHDIS;
	sys_write32(hcchar, (mem_addr_t)&ch->regs->hcchar);
}

static void ch_schedule_interrupt(const struct device *dev,
				  struct uhc_dwc2_channel *const ch)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	struct uhc_transfer *const xfer = ch->xfer;
	uint32_t hfnum;
	uint16_t current_frame;

	hfnum = sys_read32((mem_addr_t)&base->hfnum);
	current_frame = usb_dwc2_get_hfnum_frnum(hfnum);

	if (!ch->data->periodic_started) {
		/*
		 * We don't start the interrupt transfer immediately,
		 * just schedule at the next frame
		 * and calculate the parity in ch_start_interrupt()
		 */
		ch->data->scheduled_frame = (current_frame + 1U) & PERIODIC_FRAME_MASK;
		ch->data->periodic_started = true;
	} else {
		/*
		 * The interrupt transfer is already active,
		 * preserve periodic phase by using the polling interval
		 * and mark the channel for periodic transfer in the closest SOF
		 */

		/* TODO: Consider the High-speed microframes as well, only Full-speed for now */
		ch->data->scheduled_frame = (ch->data->scheduled_frame + xfer->interval) &
					     PERIODIC_FRAME_MASK;
		ch->data->periodic_scheduled = true;
	}
}

/*
 * A parked interrupt transfer is polled at its scheduled frame, or at the next
 * frame if that one has passed.
 */
static void ch_resume_interrupt(const struct device *dev,
				struct uhc_dwc2_channel *const ch)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint16_t frame = usb_dwc2_get_hfnum_frnum(sys_read32((mem_addr_t)&base->hfnum));

	ch->data->periodic_scheduled = false;
	if (periodic_frame_overrun(frame, ch->data->scheduled_frame)) {
		ch->data->scheduled_frame = (frame + 1U) & PERIODIC_FRAME_MASK;
	}
}

static void ch_start_interrupt(const struct device *dev,
			       struct uhc_dwc2_channel *const ch)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	struct uhc_transfer *const xfer = ch->xfer;
	mem_addr_t dma_addr;
	uint16_t pkt_cnt;
	uint32_t hctsiz;
	uint32_t hcchar;
	uint32_t hfnum;
	uint16_t frame;

	ch->length = MIN(net_buf_tailroom(xfer->buf), xfer->mps);
	dma_addr = (mem_addr_t)net_buf_tail(xfer->buf);

	LOG_DBG("INT IN, ch=%u, ep=%02Xh, mps=%u, interval=%u, size=%u, pid=%u, frame=%u",
		ch->index,
		xfer->ep,
		xfer->mps,
		xfer->interval,
		ch->length,
		ch->data->next_pid,
		ch->data->scheduled_frame);

	pkt_cnt = calc_packet_count(ch->length, xfer->mps);

	/* TODO: Do not forget to flush pids on the device disconnection */

	hctsiz = usb_dwc2_set_hctsiz_pid(ch->data->next_pid) |
		 usb_dwc2_set_hctsiz_pktcnt(pkt_cnt) |
		 usb_dwc2_set_hctsiz_xfersize(ch->length);

	if (ch->length > 0) {
		if (USB_EP_DIR_IS_IN(xfer->ep)) {
			sys_cache_data_invd_range((void *)dma_addr, ch->length);
		} else {
			sys_cache_data_flush_range((void *)dma_addr, ch->length);
		}
	}

	uhc_dwc2_quirk_dma_addr_xlate(dev, &dma_addr);
	sys_write32(hctsiz, (mem_addr_t)&ch->regs->hctsiz);
	sys_write32((uint32_t)dma_addr, (mem_addr_t)&ch->regs->hcdma);

	hfnum = sys_read32((mem_addr_t)&base->hfnum);
	frame = usb_dwc2_get_hfnum_frnum(hfnum);

	if (periodic_frame_overrun(frame, ch->data->scheduled_frame)) {
		/* We already missed the frame, schedule to the next suitable frame */
		ch_schedule_interrupt(dev, ch);
		/* TODO: Emulate the situation, when we passed two frame intervals */
		return;
	}

	hcchar = sys_read32((mem_addr_t)&ch->regs->hcchar);

	if (ch->data->scheduled_frame & 1U) {
		hcchar |= USB_DWC2_HCCHAR_ODDFRM;
	} else {
		hcchar &= ~USB_DWC2_HCCHAR_ODDFRM;
	}

	hcchar |= USB_DWC2_HCCHAR_CHENA;
	hcchar &= ~USB_DWC2_HCCHAR_CHDIS;
	sys_write32(hcchar, (mem_addr_t)&ch->regs->hcchar);
}

static void ch_reinit(const struct device *dev,
		      struct uhc_dwc2_channel *const ch)
{
	uint32_t hcchar;

	/* Clear old channel interrupts before re-enabling. */
	sys_write32(0xFFFFFFFFU, (mem_addr_t)&ch->regs->hcint);
	ch->halt_park = false;

	/* TODO: check, if it might be a good this to do anything before the re-init */

	switch (ch->xfer->type) {
	case USB_EP_TYPE_CONTROL:
		/* Re-enable the channel using the already-programmed HCTSIZ/HCDMA. */
		hcchar = sys_read32((mem_addr_t)&ch->regs->hcchar);
		hcchar |= USB_DWC2_HCCHAR_CHENA;
		hcchar &= ~USB_DWC2_HCCHAR_CHDIS;
		sys_write32(hcchar, (mem_addr_t)&ch->regs->hcchar);
		break;
	case USB_EP_TYPE_BULK:
		ch_start_bulk(dev, ch);
		break;
	case USB_EP_TYPE_INTERRUPT:
		ch_schedule_interrupt(dev, ch);
		ch_start_interrupt(dev, ch);
		break;
	default:
		LOG_ERR("Reinit channel with type=%u isn't supported yet", ch->xfer->type);
		break;
	}
}

/*
 * Start the next run of a bulk transfer that the last one did not finish,
 * unless the device ended it with a short packet.
 */
static bool ch_continue_bulk(const struct device *dev, struct uhc_dwc2_channel *const ch)
{
	struct uhc_transfer *const xfer = ch->xfer;
	uint32_t hctsiz;

	if (xfer->type != USB_EP_TYPE_BULK) {
		return false;
	}

	if (USB_EP_DIR_IS_IN(xfer->ep)) {
		hctsiz = sys_read32((mem_addr_t)&ch->regs->hctsiz);
		if (usb_dwc2_get_hctsiz_xfersize(hctsiz) != 0U ||
		    ch->length == net_buf_tailroom(xfer->buf)) {
			return false;
		}
	} else if (ch->length == xfer->buf->len) {
		return false;
	}

	ch_complete_data(dev, ch);
	if (USB_EP_DIR_IS_OUT(xfer->ep)) {
		net_buf_pull(xfer->buf, ch->length);
	}

	ch_reinit(dev, ch);

	return true;
}

static void port_start_periodic(const struct device *dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint32_t hfnum;
	uint16_t next_frame;

	hfnum = sys_read32((mem_addr_t)&base->hfnum);
	next_frame = (usb_dwc2_get_hfnum_frnum(hfnum) + 1U) & PERIODIC_FRAME_MASK;

	for (uint8_t idx = 0; idx < priv->numhstchnl; idx++) {
		struct uhc_dwc2_channel *const ch = &priv->ch[idx];

		if (ch->xfer == NULL || ch->data == NULL || !ch->data->periodic_scheduled) {
			continue;
		}

		if (next_frame == ch->data->scheduled_frame) {
			LOG_DBG("TODO: Channel%d schedule periodic to frame=%u",
				ch->index,
				ch->data->scheduled_frame);
			ch->data->periodic_scheduled = false;
			ch_start_interrupt(dev, ch);
		}
	}
}

static inline void submit_new_device(const struct device *dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint32_t hprt = sys_read32((mem_addr_t)&base->hprt);

	switch (usb_dwc2_get_hprt_prtspd(hprt)) {
	case USB_DWC2_HPRT_PRTSPD_HIGH:
		uhc_submit_event(dev, UHC_EVT_DEV_CONNECTED_HS, 0);
		break;
	case USB_DWC2_HPRT_PRTSPD_FULL:
		uhc_submit_event(dev, UHC_EVT_DEV_CONNECTED_FS, 0);
		break;
	case USB_DWC2_HPRT_PRTSPD_LOW:
		uhc_submit_event(dev, UHC_EVT_DEV_CONNECTED_LS, 0);
		break;
	default:
		LOG_WRN("Port has unexpected speed, submit as full speed");
		uhc_submit_event(dev, UHC_EVT_DEV_CONNECTED_FS, 0);
		break;
	}

	priv->has_device = true;
}

/*
 * Give back the channels of a device that is gone. Its transfers are not
 * returned: the host stack frees them along with the device.
 */
static void ch_release_all(const struct device *dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);

	for (uint8_t idx = 0; idx < priv->numhstchnl; idx++) {
		struct uhc_dwc2_channel *const ch = &priv->ch[idx];

		if (ch->xfer == NULL) {
			continue;
		}

		LOG_DBG("Channel%u still held by the removed device", ch->index);
		(void)atomic_set(&ch->events, 0);
		ch->hcint_cplt_pending = 0U;
		ch->error_count = 0U;
		ch_release(dev, ch);
	}
}

static inline void submit_dev_gone(const struct device *dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);

	if (!priv->has_device) {
		return;
	}

	uhc_submit_event(dev, UHC_EVT_DEV_REMOVED, 0);
	priv->has_device = false;
}

static int validate_control_xfer(const struct uhc_transfer *xfer)
{
	const struct usb_setup_packet *setup;
	uint16_t wLength;

	/* Only via EP0 */
	if (USB_EP_GET_IDX(xfer->ep) != 0) {
		LOG_ERR("Control transfer must use endpoint 0");
		return -EINVAL;
	}

	/* Has correct MPS */
	if ((xfer->mps != 8) && (xfer->mps != 16) &&
	    (xfer->mps != 32) && (xfer->mps != 64)) {
		LOG_ERR("Invalid control MPS %u", xfer->mps);
		return -EINVAL;
	}

	/* For DMA, pointer should be DMA aligned */
	if (!IS_ALIGNED(xfer->setup_pkt, 4)) {
		LOG_ERR("Setup packet address %p is not 4-byte aligned",
			xfer->setup_pkt);
		return -EINVAL;
	}

	setup = (const struct usb_setup_packet *)xfer->setup_pkt;
	wLength = sys_le16_to_cpu(setup->wLength);

	/* For data stage, xfer object should hold the buffer */
	if ((wLength != 0) && (xfer->buf == NULL)) {
		LOG_ERR("Control transfer with data stage requires buffer");
		return -EINVAL;
	}

	if (usb_reqtype_is_to_host(setup)) {
		/* Transfer has DATA IN step, so the buffer size should be enough */
		if ((xfer->buf != NULL) &&
		     wLength > net_buf_tailroom(xfer->buf)) {
			LOG_ERR("Control IN buffer is too small: wLength=%u tailroom=%zu",
			wLength, net_buf_tailroom(xfer->buf));
			return -EINVAL;
		}
		/* For DMA, buffer pointer should be also aligned */
		if ((xfer->buf != NULL) && !IS_ALIGNED(net_buf_tail(xfer->buf), 4)) {
			LOG_WRN("Control IN buffer tail %p is not 4-byte aligned",
				net_buf_tail(xfer->buf));
			return -EINVAL;
		}
	} else {
		/* Transfer has DATA OUT step, wLength != 0 but buffer is absent or too small */
		if ((wLength != 0) &&
		    (xfer->buf != NULL) &&
		    (wLength > xfer->buf->len)) {
			LOG_ERR("Control OUT buffer is too small or absent: wLength=%u", wLength);
			return -EINVAL;
		}
		/* For DMA, buffer pointer should be also aligned */
		if ((xfer->buf != NULL) && !IS_ALIGNED(xfer->buf->data, 4)) {
			LOG_WRN("Control OUT buffer data %p is not 4-byte aligned",
				xfer->buf->data);
			return -EINVAL;
		}
	}

	return 0;
}

static int validate_bulk_xfer(const struct uhc_transfer *xfer)
{
	uint32_t size;

	if (USB_EP_GET_IDX(xfer->ep) == 0) {
		LOG_ERR("Bulk transfer cannot use endpoint 0");
		return -EINVAL;
	}

	if (xfer->mps == 0) {
		LOG_ERR("Bulk transfer MPS is zero");
		return -EINVAL;
	}

	if ((xfer->mps != 8) && (xfer->mps != 16) &&
	    (xfer->mps != 32) && (xfer->mps != 64) &&
	    (xfer->mps != 512)) {
		LOG_ERR("Invalid bulk MPS %u", xfer->mps);
		return -EINVAL;
	}

	if (xfer->buf == NULL) {
		LOG_ERR("Bulk transfer requires buffer");
		return -EINVAL;
	}

	if (USB_EP_DIR_IS_IN(xfer->ep)) {
		size = net_buf_tailroom(xfer->buf);

		if (size == 0) {
			LOG_ERR("Bulk IN transfer has no tailroom");
			return -ENOMEM;
		}

		if (!IS_ALIGNED(net_buf_tail(xfer->buf), 4)) {
			LOG_ERR("Bulk IN buffer tail %p is not 4-byte aligned",
				net_buf_tail(xfer->buf));
			return -EINVAL;
		}
	} else {
		size = xfer->buf->len;

		/* TODO: Support Bulk ZLP if needed [required in CDC ACM] */
		if (size == 0) {
			LOG_ERR("Bulk OUT ZLP is not supported yet");
			return -ENOTSUP;
		}

		if (!IS_ALIGNED(xfer->buf->data, 4)) {
			LOG_ERR("Bulk OUT buffer data %p is not 4-byte aligned",
				xfer->buf->data);
			return -EINVAL;
		}
	}

	return 0;
}


static int validate_interrupt_xfer(const struct uhc_transfer *xfer)
{
	if (USB_EP_GET_IDX(xfer->ep) == 0) {
		LOG_ERR("Interrupt transfer cannot use endpoint 0");
		return -EINVAL;
	}

	if (xfer->buf == NULL) {
		LOG_ERR("Interrupt transfer requires buffer");
		return -EINVAL;
	}
	/* TODO: Support only IN EP for now */
	if (!USB_EP_DIR_IS_IN(xfer->ep)) {
		LOG_ERR("Interrupt OUT is not supported yet");
		return -ENOTSUP;
	}

	if (xfer->mps == 0U || xfer->mps > 1024U) {
		LOG_ERR("Invalid interrupt MPS %u", xfer->mps);
		return -EINVAL;
	}

	/* TODO: Support High-bandwidth with several transactions per microframe */
	if (USB_MPS_ADDITIONAL_TRANSACTIONS(xfer->mps) != 0U) {
		LOG_ERR("High-bandwidth interrupt endpoints are not supported yet");
		return -ENOTSUP;
	}

	if (xfer->interval == 0U) {
		LOG_ERR("Interrupt transfer interval is zero");
		return -EINVAL;
	}

	/* The buffer must have space for at least one packet. */
	if (net_buf_tailroom(xfer->buf) == 0) {
		LOG_ERR("Interrupt IN transfer has no tailroom");
		return -ENOMEM;
	}

	/*
	 * DWC2 DMA mode requires word-aligned DMA buffers.
	 * For IN, DMA writes to net_buf_tail().
	 */
	if (!IS_ALIGNED(net_buf_tail(xfer->buf), 4)) {
		LOG_ERR("Interrupt IN buffer tail %p is not 4-byte aligned",
			net_buf_tail(xfer->buf));
		return -EINVAL;
	}

	return 0;
}

static int submit_xfer(const struct device *const dev, struct uhc_transfer *const xfer)
{
	struct uhc_dwc2_channel *ch = NULL;
	int ret;

	LOG_DBG("addr=%u, ep=%02Xh, mps=%d, int=%d, start_frame=%d, stage=%d, no_status=%d",
		xfer->udev->addr, xfer->ep, xfer->mps, xfer->interval,
		xfer->start_frame, xfer->stage, xfer->no_status);

	switch (xfer->type) {
	case USB_EP_TYPE_CONTROL:
		ret = validate_control_xfer(xfer);
		break;
	case USB_EP_TYPE_BULK:
		ret = validate_bulk_xfer(xfer);
		break;
	case USB_EP_TYPE_INTERRUPT:
		ret = validate_interrupt_xfer(xfer);
		break;
	default:
		LOG_ERR("Submit xfer with type=%u isn't supported yet", xfer->type);
		return -EINVAL;
	}

	if (ret != 0) {
		LOG_ERR("Invalid xfer for transfer: type=%u, err=%d", xfer->type, ret);
		return ret;
	}

	ret = ch_claim(dev, xfer, &ch);
	if (ret != 0) {
		if (ret != -EBUSY) {
			LOG_ERR("Failed to claim channel: %d", ret);
		}
		return ret;
	}

	ret = ch_configure(dev, ch);
	if (ret != 0) {
		LOG_ERR("Failed to configure channel: %d", ret);
		ch_release(dev, ch);
		return ret;
	}

	switch (xfer->type) {
	case USB_EP_TYPE_CONTROL:
		ch_start_control(dev, ch);
		break;
	case USB_EP_TYPE_BULK:
		ch_start_bulk(dev, ch);
		break;
	case USB_EP_TYPE_INTERRUPT:
		if (ch->data->periodic_started) {
			ch_resume_interrupt(dev, ch);
		} else {
			ch_schedule_interrupt(dev, ch);
		}
		ch_start_interrupt(dev, ch);
		break;
	default:
		LOG_ERR("Start channel with type %d isn't supported yet", xfer->type);
		ch_release(dev, ch);
		return -EINVAL;
	}

	return ret;
}

/*
 * Whether a transfer can be started now: an interrupt transfer parked by
 * ch_park() only one frame ahead of its next poll.
 */
static bool xfer_is_due(const struct device *const dev, const struct uhc_transfer *const xfer)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	struct uhc_dwc2_channel_data *data;
	uint16_t next_frame;

	if (xfer->type != USB_EP_TYPE_INTERRUPT) {
		return true;
	}

	data = ch_data_find(priv, xfer->udev->addr, xfer->ep);
	if (data == NULL || data->parked != xfer) {
		return true;
	}

	next_frame = (usb_dwc2_get_hfnum_frnum(sys_read32((mem_addr_t)&base->hfnum)) + 1U) &
		     PERIODIC_FRAME_MASK;

	return periodic_frame_overrun(next_frame, data->scheduled_frame);
}

/* Whether another transfer of the endpoint is on a channel or parked */
static bool ep_is_busy(struct uhc_dwc2_data *const priv, const struct uhc_transfer *const xfer)
{
	struct uhc_dwc2_channel_data *data = ch_data_find(priv, xfer->udev->addr, xfer->ep);

	if (data != NULL && data->parked != NULL && data->parked != xfer) {
		return true;
	}

	for (uint32_t idx = 0; idx < priv->numhstchnl; idx++) {
		const struct uhc_transfer *const active = priv->ch[idx].xfer;

		if (active != NULL && active->udev->addr == xfer->udev->addr &&
		    active->ep == xfer->ep) {
			return true;
		}
	}

	return false;
}

/*
 * Transfers wait for a channel: a bulk IN endpoint that NAKs, a device with
 * nothing to send, gives its channel back (see ch_handle_in_bulk_control()).
 */
static void ch_unmask_nak(const struct device *const dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);

	for (uint32_t idx = 0; idx < priv->numhstchnl; idx++) {
		struct uhc_dwc2_channel *const ch = &priv->ch[idx];

		if (ch->xfer != NULL && ch->xfer->type == USB_EP_TYPE_BULK &&
		    USB_EP_DIR_IS_IN(ch->xfer->ep) && !ch->halt_cancel && !ch->halt_park) {
			sys_set_bits((mem_addr_t)&ch->regs->hcintmsk, USB_DWC2_HCINT_NAK);
		}
	}
}

static bool xfer_is_active(struct uhc_dwc2_data *const priv,
			   const struct uhc_transfer *const xfer)
{
	for (uint32_t idx = 0; idx < priv->numhstchnl; idx++) {
		if (priv->ch[idx].xfer == xfer) {
			return true;
		}
	}

	return false;
}

/*
 * Walk the transfer list and start any pending transfer that can be served
 * right now. Must be called with the internal lock (uhc_lock_internal()) held.
 *
 * Nothing starts while no device is on the root port: the core is reset on a
 * disconnect, and a channel started on the empty port never runs and never
 * halts, so its transfer could not even be cancelled. The transfers wait in
 * the list until the device that queued them is removed and dequeues them.
 */
static void submit_pending(const struct device *const dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct uhc_data *const data = dev->data;
	struct uhc_transfer *xfer, *tmp;
	bool waiting = false;
	int ret;

	if (!priv->has_device) {
		(void)atomic_set(&priv->waiting, false);
		return;
	}

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&data->ctrl_xfers, xfer, tmp, node) {
		/* Skip transfers already assigned to a channel */
		if (xfer_is_active(priv, xfer)) {
			continue;
		}

		/* A parked interrupt transfer waits for its next poll */
		if (!xfer_is_due(dev, xfer)) {
			continue;
		}

		/* No channel can be claimed: does this transfer wait for one? */
		if (priv->free_chs == 0) {
			if (xfer->err != -ECONNRESET && !ep_is_busy(priv, xfer)) {
				waiting = true;
				break;
			}
			continue;
		}

		ret = submit_xfer(dev, xfer);
		if (ret == -EBUSY) {
			/* Endpoint busy, retry on next completion */
			continue;
		}

		if (ret != 0) {
			/* Error, return the transfer to the higher layer */
			LOG_ERR("Dropping xfer %p, submit failed: %d", (void *)xfer, ret);
			uhc_xfer_return(dev, xfer, ret);
		}
	}

	(void)atomic_set(&priv->waiting, waiting);
	if (waiting) {
		ch_unmask_nak(dev);
	}
}

static void port_handle_events(const struct device *dev, uint32_t event_mask)
{
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);

	LOG_DBG("Port events: %08Xh", event_mask);

	if (event_mask & BIT(UHC_DWC2_EVENT_PORT_CONNECTION)) {
		/* Port connected */
		LOG_DBG("Port connected");
		/* Debounce port connection */
		if (port_debounce(dev, UHC_DWC2_EVENT_PORT_CONNECTION)) {
			/* Do first reset in the driver */
			port_reset(dev);
			/* Notify the higher logic about the new device */
			submit_new_device(dev);
		} else {
			/* TODO: Implement handling */
			LOG_ERR("Port changed during debouncing connect");
		}
	}

	if (event_mask & BIT(UHC_DWC2_EVENT_PORT_DISCONNECTION)) {
		/*
		 * The core disables the port on a disconnect, so tear down even
		 * if the line reads connected again after the debounce.
		 */
		if (port_debounce(dev, UHC_DWC2_EVENT_PORT_DISCONNECTION)) {
			LOG_DBG("Port disconnected");
		} else {
			LOG_WRN("Port reconnected during disconnect debounce");
		}

		ch_release_all(dev);
		/* Notify upper layer */
		submit_dev_gone(dev);
		/* Reset the controller to handle new connection */
		soft_reset(dev);
		/* Prepare for device connection */
		port_enable(dev);
	}

	if (event_mask & BIT(UHC_DWC2_EVENT_PORT_ERROR)) {
		LOG_DBG("Port error");
		ch_release_all(dev);
		/* Notify upper layer */
		submit_dev_gone(dev);
		/* TODO: recover from the error */

		/* Reset the controller to handle new connection */
		soft_reset(dev);
		/* Prepare for device connection */
		port_enable(dev);
	}

	if (event_mask & BIT(UHC_DWC2_EVENT_PORT_OVERCURRENT)) {
		LOG_ERR("Port overcurrent");
		/* TODO: Handle overcurrent */
		LOG_WRN("Handle overcurrent is not implemented");
		/* Just power off the port via registers */
		dwc2_set_power(base, false);
	}

	if (event_mask & BIT(UHC_DWC2_EVENT_SUSPEND)) {
		port_suspend(dev);
	}

	if (event_mask & BIT(UHC_DWC2_EVENT_RESUME)) {
		port_resume(dev);
	}

	if (event_mask & BIT(UHC_DWC2_EVENT_SOF)) {
		port_start_periodic(dev);
	}
}

static void ch_handle_events(const struct device *dev, struct uhc_dwc2_channel *ch)
{
	uint32_t events = (uint32_t)atomic_set(&ch->events, 0);
	struct uhc_transfer *const xfer = ch->xfer;
	int err = -EIO;

	if (xfer == NULL) {
		/*
		 * The channel was released while its event was already raised,
		 * for example the transfer was dequeued.
		 */
		return;
	}

	LOG_DBG("Thread channel%d events: %08Xh", ch->index, events);

	if (events & BIT(UHC_DWC2_CHANNEL_DO_RELEASE)) {
		/* CANCELLED, ERROR, STALL and COMPLETE are mutually exclusive */
		if (events & BIT(UHC_DWC2_CHANNEL_EVENT_CANCELLED)) {
			err = -ECONNRESET;
			ch_save_toggle(ch);
		} else if (events & BIT(UHC_DWC2_CHANNEL_EVENT_ERROR)) {
			err = -EIO;
			ch_save_toggle(ch);
		} else if (events & BIT(UHC_DWC2_CHANNEL_EVENT_STALL)) {
			err = -EPIPE;
		} else if (events & BIT(UHC_DWC2_CHANNEL_EVENT_CPLT)) {
			if (ch_continue_bulk(dev, ch)) {
				return;
			}

			err = 0;
			ch_complete(dev, ch);
		} else {
			LOG_ERR("Channel%d has unhandled events", ch->index);
		}

		ch_release(dev, ch);

		uhc_xfer_return(dev, xfer, err);
	} else if (events & BIT(UHC_DWC2_CHANNEL_DO_PARK)) {
		/* Keep what was received and the toggle, the transfer resumes later */
		ch_rewind_bulk(ch);
		ch_park(dev, ch);
	} else {
		/* Reinit/rewind transfer */
		if (events & BIT(UHC_DWC2_CHANNEL_DO_REWIND)) {
			ch_rewind_bulk(ch);
		}

		if (events & BIT(UHC_DWC2_CHANNEL_DO_REINIT)) {
			ch_reinit(dev, ch);
		}

		if (events & BIT(UHC_DWC2_CHANNEL_DO_WAIT_SOF)) {
			/* Nothing to read: no channel until the next poll */
			ch_schedule_interrupt(dev, ch);
			ch_park(dev, ch);
		}
	}
}

static void uhc_dwc2_isr_handler(const struct device *dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint32_t gintsts;
	uint32_t hprt = 0;
	uint32_t ch_events = 0;
	unsigned int ch_index;

	/* Read and clear core interrupt status */
	gintsts = sys_read32((mem_addr_t)&base->gintsts);
	sys_write32(gintsts, (mem_addr_t)&base->gintsts);

	LOG_DBG("GINTSTS=0x%08X", gintsts);

	/* Handle disconnect first */
	if (gintsts & USB_DWC2_GINTSTS_DISCONNINT) {
		/* Port disconnected */
		port_debounce_lock(dev);
		k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_PORT_DISCONNECTION));
	}

	/* To have better throughput, handle channels right after disconnection */
	if (gintsts & USB_DWC2_GINTSTS_HCHINT) {
		/* Handle pending channel event  */
		uint32_t haint = sys_read32((mem_addr_t)&base->haint);

		LOG_DBG("HAINT 0x%08x", haint);

		/* Channel count might be configured via menuconfig, trim it if needed */
		if (haint & ~BIT_MASK(MAX_CHANNELS)) {
			haint &= BIT_MASK(MAX_CHANNELS);
			LOG_WRN("HAINT trimmed to valid channel mask 0x%08X", haint);
		}

		while (haint != 0U) {
			/* Channel index = channel number - 1 */
			ch_index = __builtin_ffs(haint) - 1U;

			__ASSERT_NO_MSG(priv->ch[ch_index].index == ch_index);

			ch_events = ch_handle_irq_events(dev, &priv->ch[ch_index]);
			if (ch_events) {
				atomic_or(&priv->ch[ch_index].events, ch_events);
				k_event_post(&priv->events,
					BIT(UHC_DWC2_EVENT_PORT_PEND_CHANNEL + ch_index));
			}
			haint &= ~BIT(ch_index);
		}
	}

	if (gintsts & USB_DWC2_GINTSTS_PRTINT) {
		/* Port interrupt, read and clear all, except port enable */
		hprt = sys_read32((mem_addr_t)&base->hprt);
		sys_write32(hprt & ~USB_DWC2_HPRT_PRTENA, (mem_addr_t)&base->hprt);

		LOG_DBG("HPRT 0x%08x", hprt);

		/* Handle port overcurrent as it is a failure state */
		if (hprt & USB_DWC2_HPRT_PRTOVRCURRCHNG) {
			/* TODO: Overcurrent or overcurrent clear? */
			k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_PORT_OVERCURRENT));
		}

		/* Handle port change */
		if (hprt & USB_DWC2_HPRT_PRTENCHNG) {
			if (hprt & USB_DWC2_HPRT_PRTENA) {
				/* Configure Host timings */
				dwc2_config_timings(base);
				/* Give port enable semaphore to unlock bus reset sequence */
				k_sem_give(&priv->sem_port_enabled);
			} else {
				/* Host port has been disabled */
				k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_PORT_DISABLED));
			}
		}

		/* Handle port connection */
		if (hprt & USB_DWC2_HPRT_PRTCONNDET && !priv->debouncing) {
			/* Port connected */
			port_debounce_lock(dev);
			k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_PORT_CONNECTION));
		}
	}

	if (gintsts & USB_DWC2_GINTSTS_WKUPINT) {
		k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_RESUME));
	}

	if (gintsts & USB_DWC2_GINTSTS_SOF) {
		k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_SOF));
	}

	(void)uhc_dwc2_quirk_irq_clear(dev);
}

/*
 * Process transfers marked for cancellation by uhc_dwc2_dequeue(). Runs in the
 * driver thread, so it owns all channel state. The transfer's channel is
 * halted and released with the controller interrupt disabled, so the ISR
 * cannot read or post an event for a channel being torn down.
 */
static void dequeue_cancelled(const struct device *dev)
{
	const struct uhc_dwc2_config *const config = dev->config;
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct uhc_data *const data = dev->data;
	struct uhc_transfer *xfer, *tmp;

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&data->ctrl_xfers, xfer, tmp, node) {
		struct uhc_dwc2_channel *ch = NULL;
		bool halting = false;

		if (xfer->err != -ECONNRESET) {
			continue;
		}

		/* Find the channel the transfer is assigned to, if any */
		for (uint32_t idx = 0; idx < priv->numhstchnl; idx++) {
			if (priv->ch[idx].xfer == xfer) {
				ch = &priv->ch[idx];
				break;
			}
		}

		if (ch != NULL) {
			/*
			 * Initiate halting with the controller interrupt
			 * disabled, so the ISR cannot run for this channel
			 * concurrently.
			 */
			config->irq_disable_func(dev);

			halting = ch_halt_initiate(ch);
			if (!halting) {
				/*
				 * Channel was no longer running, finish the
				 * teardown here.
				 */
				atomic_set(&ch->events, 0);
				k_event_clear(&priv->events,
					BIT(UHC_DWC2_EVENT_PORT_PEND_CHANNEL + ch->index));
				ch_save_toggle(ch);
				ch_release(dev, ch);
			}

			config->irq_enable_func(dev);
		}

		if (halting) {
			/*
			 * Halt initiated and will be finished in
			 * ch_handle_events():
			 */
			continue;
		}

		if (ch == NULL) {
			ch_data_unpark(priv, xfer);
		}

		/* Return pending or already-stopped transfer */
		uhc_xfer_return(dev, xfer, -ECONNRESET);
	}
}

static void uhc_dwc2_thread(void *arg0, void *arg1, void *arg2)
{
	const struct device *const dev = (const struct device *)arg0;
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	uint32_t event_mask;

	while (true) {
		event_mask = k_event_wait_safe(&priv->events, UINT32_MAX, false, K_FOREVER);

		uhc_lock_internal(dev, K_FOREVER);

		/* Handle port events */
		port_handle_events(dev, event_mask);

		/* Iterate channels events */
		for (uint32_t index = 0; index < MAX_CHANNELS; index++) {
			if (event_mask & BIT(UHC_DWC2_EVENT_PORT_PEND_CHANNEL + index)) {
				ch_handle_events(dev, &priv->ch[index]);
			}
		}

		/*
		 * Cancel transfers marked for dequeue. On a disconnect the
		 * channels are released, and a halt started to cancel a
		 * transfer never ends: return those transfers too.
		 */
		if (event_mask & (BIT(UHC_DWC2_EVENT_DEQUEUE) |
				  BIT(UHC_DWC2_EVENT_PORT_DISCONNECTION) |
				  BIT(UHC_DWC2_EVENT_PORT_ERROR))) {
			dequeue_cancelled(dev);
		}

		/* Check if a new transfer can be started */
		submit_pending(dev);

		uhc_unlock_internal(dev);
	}
}

static int uhc_dwc2_lock(const struct device *const dev)
{
	struct uhc_data *data = dev->data;

	return k_mutex_lock(&data->mutex, K_FOREVER);
}

static int uhc_dwc2_unlock(const struct device *const dev)
{
	struct uhc_data *data = dev->data;

	return k_mutex_unlock(&data->mutex);
}

static int uhc_dwc2_sof_enable(const struct device *const dev)
{
	/* Controller automatically enables SOFs */
	return 0;
}

static int uhc_dwc2_bus_suspend(const struct device *const dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint32_t hprt;

	hprt = sys_read32((mem_addr_t)&base->hprt);
	if (hprt & USB_DWC2_HPRT_PRTSUSP) {
		return -EALREADY;
	}

	k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_SUSPEND));
	return 0;
}

static int uhc_dwc2_bus_reset(const struct device *const dev)
{
	int ret;

	ret = port_reset(dev);
	if (ret != 0) {
		LOG_ERR("Unable to reset root port");
		return ret;
	}

	uhc_submit_event(dev, UHC_EVT_RESETED, 0);

	return 0;
}

static int uhc_dwc2_bus_resume(const struct device *const dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);

	k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_RESUME));

	return 0;
}

static int uhc_dwc2_enqueue(const struct device *const dev, struct uhc_transfer *const xfer)
{
	(void)uhc_xfer_append(dev, xfer);

	/*
	 * Try to start a new transfer. If no channel/endpoint is free it stays
	 * in the list and is started later from the completion path.
	 */
	submit_pending(dev);

	return 0;
}

static int uhc_dwc2_dequeue(const struct device *const dev, struct uhc_transfer *const xfer)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct uhc_data *const data = dev->data;
	struct uhc_transfer *tmp;

	/*
	 * Mark the queued transfer as cancelled. The dequeue process itself
	 * will take place in the driver's thread.
	 */
	SYS_DLIST_FOR_EACH_CONTAINER(&data->ctrl_xfers, tmp, node) {
		if (tmp == xfer) {
			tmp->err = -ECONNRESET;
			k_event_post(&priv->events, BIT(UHC_DWC2_EVENT_DEQUEUE));
			break;
		}
	}

	return 0;
}

static int uhc_dwc2_preinit(const struct device *const dev)
{
	DEVICE_MMIO_NAMED_MAP(dev, core, K_MEM_CACHE_NONE);
	const struct uhc_dwc2_config *const config = dev->config;
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	int ret;

	for (uint32_t idx = 0; idx < MAX_CHANNELS; idx++) {
		priv->ch[idx].index = idx;
		priv->ch[idx].regs =
			(struct usb_dwc2_host_chan *)((mem_addr_t)base + USB_DWC2_HCCHAR(idx));
	}

	k_thread_create(&priv->thread,
		config->stack,
		config->stack_size,
		uhc_dwc2_thread,
		(void *)dev, NULL, NULL,
		K_PRIO_COOP(CONFIG_UHC_DWC2_THREAD_PRIORITY),
		K_ESSENTIAL,
		K_NO_WAIT);
	k_thread_name_set(&priv->thread, dev->name);

	ret = uhc_dwc2_quirk_post_preinit(dev);
	if (ret != 0) {
		LOG_ERR("Quirk post preinit failed %d", ret);
		return ret;
	}

	return 0;
}

static int uhc_dwc2_init(const struct device *const dev)
{
	struct uhc_dwc2_data *const priv = uhc_get_private(dev);
	struct usb_dwc2_reg *const base = uhc_dwc2_get_base(dev);
	uint32_t hcfg;
	uint32_t hfir;
	uint32_t gsnpsid;
	uint32_t gintsts;
	int ret;

	memset(priv->ch_data, 0, sizeof(priv->ch_data));

	for (uint32_t idx = 0; idx < MAX_CHANNELS; idx++) {
		priv->ch[idx].length = 0;
	}

	ret = uhc_dwc2_quirk_pre_init(dev);
	if (ret != 0) {
		LOG_ERR("Quirk pre init failed %d", ret);
		return ret;
	}

	gsnpsid = sys_read32((mem_addr_t)&base->gsnpsid);
	if (gsnpsid == 0) {
		LOG_ERR("Unexpected GSNPSID 0x%08x", gsnpsid);
		return -ENOTSUP;
	}

	LOG_DBG("DWC2 Core rev. %04x", usb_dwc2_get_gsnpsid_rev(gsnpsid));

	ret = dwc2_core_soft_reset(dev);
	if (ret != 0) {
		LOG_ERR("DWC2 core reset failed after PHY init: %d", ret);
		return ret;
	}

	ret = dwc2_core_init_host_gusbcfg(dev);
	if (ret != 0) {
		LOG_ERR("Unable to configure USB global register");
		return ret;
	}

	/* All channels are free after (re-)initialization */
	priv->free_chs = priv->numhstchnl;

	ret = dwc2_core_init_gahbcfg(dev);
	if (ret != 0) {
		/* TODO: Implement Slave Mode */
		LOG_WRN("DMA isn't supported, but Slave Mode isn't implemented yet");
		return ret;
	}

	hcfg = sys_read32((mem_addr_t)&base->hcfg);
	/* Only Buffer DMA for now */
	hcfg &= ~USB_DWC2_HCFG_DESCDMA;
	/* Work on maximum supported speed */
	hcfg &= ~USB_DWC2_HCFG_FSLSSUPP;
	/* Disable periodic scheduling, will enable after port is enabled */
	hcfg &= ~USB_DWC2_HCFG_PERSCHEDENA;

	sys_write32(hcfg, (mem_addr_t)&base->hcfg);

	hfir = sys_read32((mem_addr_t)&base->hfir);
	/* Enable dynamic loading if needed */
	if (usb_dwc2_get_gsnpsid_rev(gsnpsid) >
	    usb_dwc2_get_gsnpsid_rev(USB_DWC2_GSNPSID_REV_2_92A)) {
		hfir |= USB_DWC2_HFIR_HFIRRLDCTRL;
	} else {
		hfir &= ~USB_DWC2_HFIR_HFIRRLDCTRL;
	}
	sys_write32(hfir, (mem_addr_t)&base->hfir);

	/* Clear status */
	gintsts = sys_read32((mem_addr_t)&base->gintsts);
	sys_write32(gintsts, (mem_addr_t)&base->gintsts);

	return ret;
}

static int uhc_dwc2_enable(const struct device *const dev)
{
	int ret;

	ret = uhc_dwc2_quirk_pre_enable(dev);
	if (ret != 0) {
		LOG_ERR("Quirk pre enable failed %d", ret);
		return ret;
	}

	soft_reset(dev);

	port_enable(dev);

	ret = uhc_dwc2_quirk_post_enable(dev);
	if (ret != 0) {
		LOG_ERR("Quirk post enable failed %d", ret);
		return ret;
	}

	return 0;
}

static int uhc_dwc2_disable(const struct device *const dev)
{
	const struct uhc_dwc2_config *const config = dev->config;
	int ret;
	/* TODO: Check ongoing transfer? */

	submit_dev_gone(dev);

	config->irq_disable_func(dev);

	port_disable(dev);

	ret = uhc_dwc2_quirk_disable(dev);
	if (ret != 0) {
		LOG_ERR("Quirk disable failed %d", ret);
		return ret;
	}

	return 0;
}

static int uhc_dwc2_shutdown(const struct device *const dev)
{
	int ret;

	ret = uhc_dwc2_quirk_shutdown(dev);
	if (ret) {
		LOG_ERR("Quirk shutdown failed %d", ret);
		return ret;
	}

	return 0;
}

/*
 * Device Definition and Initialization
 */
static DEVICE_API(uhc, uhc_dwc2_api) = {
	/* Common */
	.lock = uhc_dwc2_lock,
	.unlock = uhc_dwc2_unlock,
	.init = uhc_dwc2_init,
	.enable = uhc_dwc2_enable,
	.disable = uhc_dwc2_disable,
	.shutdown = uhc_dwc2_shutdown,
	/* Bus related */
	.bus_reset = uhc_dwc2_bus_reset,
	.sof_enable = uhc_dwc2_sof_enable,
	.bus_suspend = uhc_dwc2_bus_suspend,
	.bus_resume = uhc_dwc2_bus_resume,
	/* EP related */
	.ep_enqueue = uhc_dwc2_enqueue,
	.ep_dequeue = uhc_dwc2_dequeue,
};

#define UHC_DWC2_DT_INST_REG_ADDR(n)						\
	COND_CODE_1(DT_NUM_REGS(DT_DRV_INST(n)),				\
		(DEVICE_MMIO_NAMED_ROM_INIT(core, DT_DRV_INST(n))),		\
		(DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(core, DT_DRV_INST(n))))

#ifndef UHC_DWC2_IRQ_DT_INST_DEFINE
#define UHC_DWC2_IRQ_DT_INST_DEFINE(n)						\
	static void uhc_dwc2_irq_enable_func_##n(const struct device *dev)	\
	{									\
		ARG_UNUSED(dev);						\
		IRQ_CONNECT(DT_INST_IRQN(n),					\
			    DT_INST_IRQ(n, priority),				\
			    uhc_dwc2_isr_handler,				\
			    DEVICE_DT_INST_GET(n),				\
			    0);							\
										\
		irq_enable(DT_INST_IRQN(n));					\
	}									\
										\
	static void uhc_dwc2_irq_disable_func_##n(const struct device *dev)	\
	{									\
		irq_disable(DT_INST_IRQN(n));					\
	}
#endif

/* Multi-instance device definition for DWC2 host controller */
#define UHC_DWC2_DEVICE_DEFINE(n)						\
										\
	K_KERNEL_STACK_DEFINE(uhc_dwc2_stack_##n,				\
		CONFIG_UHC_DWC2_STACK_SIZE);					\
										\
	UHC_DWC2_IRQ_DT_INST_DEFINE(n)						\
										\
	static struct uhc_dwc2_data uhc_dwc2_priv_##n = {			\
		.events = Z_EVENT_INITIALIZER(uhc_dwc2_priv_##n.events),	\
		.sem_port_enabled =						\
			Z_SEM_INITIALIZER(uhc_dwc2_priv_##n.sem_port_enabled,	\
					  0,					\
					  1),					\
	 };									\
										\
	static struct uhc_data uhc_data_##n = {					\
		.mutex = Z_MUTEX_INITIALIZER(uhc_data_##n.mutex),		\
		.priv = &uhc_dwc2_priv_##n,					\
	};									\
										\
	static const struct uhc_dwc2_config uhc_dwc2_config_##n = {		\
		UHC_DWC2_DT_INST_REG_ADDR(n),					\
		.quirks = UHC_DWC2_VENDOR_QUIRK_GET(n),				\
		.quirk_data = UHC_DWC2_VENDOR_QUIRK_DATA_GET(n),		\
		.quirk_config = UHC_DWC2_VENDOR_QUIRK_CONFIG_GET(n),		\
		.stack = uhc_dwc2_stack_##n,					\
		.stack_size = K_KERNEL_STACK_SIZEOF(uhc_dwc2_stack_##n),	\
		.irq_enable_func = uhc_dwc2_irq_enable_func_##n,		\
		.irq_disable_func = uhc_dwc2_irq_disable_func_##n,		\
	};									\
										\
	DEVICE_DT_INST_DEFINE(n, uhc_dwc2_preinit, NULL,			\
		&uhc_data_##n, &uhc_dwc2_config_##n,				\
		POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE,		\
		&uhc_dwc2_api);

DT_INST_FOREACH_STATUS_OKAY(UHC_DWC2_DEVICE_DEFINE)
