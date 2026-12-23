/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * MSPI driver for the QSPI controller found on TI MSPM devices (MSPM33C3xx).
 *
 * The controller exposes three kinds of indirect frames (see the QSPI
 * chapter of the MSPM33 TRM):
 *
 *  - configuration frame: instruction + optional payload, write only,
 *    sent in SPI (1-1-1) or QPI (4-4-4) half-duplex format,
 *  - status frame: instruction followed by a read of up to 255 bytes,
 *    sent in SPI (1-1-1) or QPI (4-4-4) half-duplex format,
 *  - data frame: instruction (QSPICMDBYTE), 3/4 byte address, dummy
 *    clocks and an unbounded read, in any of the SSS/SSD/SDD/SSQ/SQQ/QQQ
 *    formats.
 *
 * In all cases the chip select stays asserted until software requests its
 * release through QSPICSCTL.CSHOLDCTL.
 *
 * Transfers are interrupt driven: the TX FIFO level interrupt feeds the
 * instruction, address and payload bytes, the RX FIFO level interrupt drains
 * received data and the TX empty interrupt signals the end of write frames.
 * The calling thread only programs the frame, sleeps until the ISR reports
 * that all data has been moved, and then closes the frame (which takes at
 * most a few serial byte times).
 */

#define DT_DRV_COMPAT ti_mspm_qspi

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/drivers/mspi/mspi_ti_mspm.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(mspi_ti_mspm_qspi, CONFIG_MSPI_LOG_LEVEL);

/* GPRCM registers */
#define QSPI_PWREN        0x0800
#define QSPI_PWREN_ENABLE BIT(0)
#define QSPI_PWREN_KEY    (0x26U << 24)

#define QSPI_RSTCTL              0x0804
#define QSPI_RSTCTL_RESETASSERT  BIT(0)
#define QSPI_RSTCTL_RESETSTKYCLR BIT(1)
#define QSPI_RSTCTL_KEY          (0xB1U << 24)

/* Clock configuration registers */
#define QSPI_CLKDIV       0x1000
#define QSPI_CLKDIV_RATIO GENMASK(2, 0)

#define QSPI_CLKSEL        0x1004
#define QSPI_CLKSEL_SYSCLK BIT(3)

/* Interrupt registers (CPU_INT) */
#define QSPI_IMASK       0x1028
#define QSPI_MIS         0x1038
#define QSPI_ISET        0x1040
#define QSPI_ICLR        0x1048
#define QSPI_INT_RX      BIT(3)
#define QSPI_INT_TX      BIT(4)
#define QSPI_INT_TXEMPTY BIT(5)
#define QSPI_INT_ALL     GENMASK(10, 0)

#define QSPI_CTL0       0x1100
#define QSPI_CTL0_SPO   BIT(8)
#define QSPI_CTL0_SPH   BIT(9)
#define QSPI_CTL0_CSSEL GENMASK(13, 12)

#define QSPI_CTL1        0x1104
#define QSPI_CTL1_ENABLE BIT(0)
#define QSPI_CTL1_CP     BIT(2)
#define QSPI_CTL1_MSB    BIT(4)

#define QSPI_CLKCTL         0x1108
#define QSPI_CLKCTL_SCR     GENMASK(9, 0)
#define QSPI_CLKCTL_DSAMPLE GENMASK(31, 28)

#define QSPI_IFLS                  0x110C
#define QSPI_IFLS_TXIFLSEL         GENMASK(2, 0)
#define QSPI_IFLS_RXIFLSEL         GENMASK(5, 3)

#define QSPI_IFLS_IFLSEL_LEVEL_ONE 7U

#define QSPI_RXDATA 0x1130
#define QSPI_TXDATA 0x1140

/* QSPI specific registers */
#define QSPI_QSPICTL0             0x1200
#define QSPI_QSPICTL0_DUMMYCLK    GENMASK(3, 0)
#define QSPI_QSPICTL0_DSIZE       GENMASK(7, 6)
#define QSPI_QSPICTL0_DSIZE_8BIT  0U
#define QSPI_QSPICTL0_CMDBYTE     GENMASK(15, 8)
#define QSPI_QSPICTL0_FORMAT      GENMASK(27, 24)
#define QSPI_QSPICTL0_ADDRMODE_4B BIT(28)

#define QSPI_QSPICTL0_FORMAT_SPI_HALF 0x1U
#define QSPI_QSPICTL0_FORMAT_QPI_HALF 0x2U
#define QSPI_QSPICTL0_FORMAT_SSS      0x8U
#define QSPI_QSPICTL0_FORMAT_SSD      0x9U
#define QSPI_QSPICTL0_FORMAT_SDD      0xAU
#define QSPI_QSPICTL0_FORMAT_SSQ      0xBU
#define QSPI_QSPICTL0_FORMAT_SQQ      0xCU
#define QSPI_QSPICTL0_FORMAT_QQQ      0xDU

#define QSPI_QSPICTL1          0x1204
#define QSPI_QSPICTL1_TXCOUNT  GENMASK(8, 0)
#define QSPI_QSPICTL1_RXCOUNT  GENMASK(23, 16)
#define QSPI_QSPICTL1_PREFETCH BIT(31)

#define QSPI_QSPITIMING 0x1208

#define QSPI_QSPIFIFOCTL         0x120C
#define QSPI_QSPIFIFOCTL_RXFLUSH BIT(0)
#define QSPI_QSPIFIFOCTL_TXFLUSH BIT(1)

#define QSPI_QSPICSCTL           0x1210
#define QSPI_QSPICSCTL_CSHOLDCTL BIT(31)

#define QSPI_QSPISTATUS          0x1234
#define QSPI_QSPISTATUS_RXFIFOE  BIT(0)
#define QSPI_QSPISTATUS_TXFIFOE  BIT(2)
#define QSPI_QSPISTATUS_TXFIFONF BIT(3)
#define QSPI_QSPISTATUS_STALL    BIT(6)
#define QSPI_QSPISTATUS_IDLE     BIT(7)

/* Hardware limits */
#define QSPI_MAX_SCLK_HZ MHZ(40)
#define QSPI_SCR_MAX     FIELD_GET(QSPI_CLKCTL_SCR, QSPI_CLKCTL_SCR)
#define QSPI_TXCOUNT_MAX FIELD_GET(QSPI_QSPICTL1_TXCOUNT, QSPI_QSPICTL1_TXCOUNT)
#define QSPI_RXCOUNT_MAX FIELD_GET(QSPI_QSPICTL1_RXCOUNT, QSPI_QSPICTL1_RXCOUNT)
#define QSPI_DUMMY_MAX   FIELD_GET(QSPI_QSPICTL0_DUMMYCLK, QSPI_QSPICTL0_DUMMYCLK)
#define QSPI_CE_MAX      FIELD_GET(QSPI_CTL0_CSSEL, QSPI_CTL0_CSSEL)
#define QSPI_ADDR_MAX    4U
/* One instruction byte followed by up to four address bytes */
#define QSPI_HDR_MAX     (1U + QSPI_ADDR_MAX)

/*
 * Upper bound for the final status polls that close a frame.
 */
#define QSPI_POLL_TIMEOUT_US 10000U

/* Per byte allowance added to the transfer timeout for interrupt servicing. */
#define QSPI_ISR_BYTE_ALLOWANCE_US 4U

struct mspi_mspm_config {
	DEVICE_MMIO_ROM;
	const struct pinctrl_dev_config *pcfg;
	const struct device *clk_dev;
	struct mspm0_sys_clock clk_sys;
	void (*irq_config_func)(void);
	struct mspi_cfg mspicfg;
	uint8_t rx_sample_delay;
};

/* State of the frame currently being moved by the ISR. */
struct qspi_frame {
	uint8_t hdr[QSPI_HDR_MAX];
	uint8_t hdr_len;
	uint8_t hdr_pos;
	const uint8_t *tx_buf;
	uint32_t tx_len;
	uint8_t *rx_buf;
	uint32_t rx_len;
};

struct mspi_mspm_data {
	DEVICE_MMIO_RAM;
	const struct mspi_dev_id *dev_id;
	enum mspi_io_mode io_mode;
	uint32_t freq;
	uint32_t max_freq;
	uint32_t clk_rate;
	uint32_t sclk_rate;
	uint8_t rx_sample_delay;
	struct qspi_frame frame;
	struct k_mutex bus_lock;
	/* Serializes configuration and transfers of the owning device */
	struct k_sem ctx_lock;
	struct k_sem done_sem;
};

static inline uint32_t mspm_qspi_read(const struct device *dev, uint32_t offset)
{
	return sys_read32(DEVICE_MMIO_GET(dev) + offset);
}

static inline void mspm_qspi_write(const struct device *dev, uint32_t offset, uint32_t val)
{
	sys_write32(val, DEVICE_MMIO_GET(dev) + offset);
}

static int mspm_qspi_wait_status(const struct device *dev, uint32_t mask, bool set)
{
	if (!WAIT_FOR(((mspm_qspi_read(dev, QSPI_QSPISTATUS) & mask) != 0U) == set,
		      QSPI_POLL_TIMEOUT_US, NULL)) {
		LOG_ERR("timeout waiting for status 0x%x=%d (status 0x%08x)", mask, set,
			mspm_qspi_read(dev, QSPI_QSPISTATUS));
		return -ETIMEDOUT;
	}

	return 0;
}

/* Called from the ISR: push header and payload bytes while there is room. */
static bool mspm_qspi_fill_tx(const struct device *dev)
{
	struct mspi_mspm_data *data = dev->data;
	struct qspi_frame *frame = &data->frame;

	while ((mspm_qspi_read(dev, QSPI_QSPISTATUS) & QSPI_QSPISTATUS_TXFIFONF) != 0U) {
		if (frame->hdr_pos < frame->hdr_len) {
			mspm_qspi_write(dev, QSPI_TXDATA, frame->hdr[frame->hdr_pos++]);
		} else if (frame->tx_len != 0) {
			mspm_qspi_write(dev, QSPI_TXDATA, *frame->tx_buf++);
			frame->tx_len--;
		} else {
			break;
		}
	}

	if (frame->hdr_pos < frame->hdr_len || frame->tx_len != 0) {
		return false;
	}

	/* Everything is queued, no more TX level events needed. */
	mspm_qspi_write(dev, QSPI_IMASK, mspm_qspi_read(dev, QSPI_IMASK) & ~QSPI_INT_TX);

	if (frame->rx_len != 0) {
		/* Read frame: completion is driven by the RX side. */
		return false;
	}

	/* Write frame: wait until the FIFO has drained. */
	mspm_qspi_write(dev, QSPI_ICLR, QSPI_INT_TXEMPTY);
	if ((mspm_qspi_read(dev, QSPI_QSPISTATUS) & QSPI_QSPISTATUS_TXFIFOE) != 0U) {
		return true;
	}

	mspm_qspi_write(dev, QSPI_IMASK, mspm_qspi_read(dev, QSPI_IMASK) | QSPI_INT_TXEMPTY);

	return false;
}

/* Called from the ISR, drain the RX FIFO into the destination buffer. */
static bool mspm_qspi_drain_rx(const struct device *dev)
{
	struct mspi_mspm_data *data = dev->data;
	struct qspi_frame *frame = &data->frame;

	while (frame->rx_len != 0 &&
	       (mspm_qspi_read(dev, QSPI_QSPISTATUS) & QSPI_QSPISTATUS_RXFIFOE) == 0U) {
		*frame->rx_buf++ = (uint8_t)mspm_qspi_read(dev, QSPI_RXDATA);
		frame->rx_len--;
	}

	return frame->rx_len == 0;
}

static void mspm_qspi_isr(const struct device *dev)
{
	struct mspi_mspm_data *data = dev->data;
	uint32_t mis = mspm_qspi_read(dev, QSPI_MIS);
	bool done = (mis & QSPI_INT_TXEMPTY) != 0U;

	/* Events are cleared before the FIFOs are serviced, see mspm_qspi_fill_tx(). */
	mspm_qspi_write(dev, QSPI_ICLR, mis);

	if ((mis & QSPI_INT_TX) != 0U && mspm_qspi_fill_tx(dev)) {
		done = true;
	}

	if ((mis & QSPI_INT_RX) != 0U && mspm_qspi_drain_rx(dev)) {
		done = true;
	}

	if (done) {
		mspm_qspi_write(dev, QSPI_IMASK, 0U);
		k_sem_give(&data->done_sem);
	}
}

static int mspm_qspi_wait_done(const struct device *dev, uint32_t timeout_us)
{
	struct mspi_mspm_data *data = dev->data;

	if (k_sem_take(&data->done_sem, K_USEC(timeout_us)) < 0) {
		return -ETIMEDOUT;
	}

	return 0;
}

static int mspm_qspi_end_frame(const struct device *dev, bool flush_rx, bool aborted)
{
	int ret;

	mspm_qspi_write(dev, QSPI_QSPICSCTL, QSPI_QSPICSCTL_CSHOLDCTL);
	if (aborted) {
		mspm_qspi_write(dev, QSPI_QSPIFIFOCTL, QSPI_QSPIFIFOCTL_TXFLUSH);
	}

	ret = mspm_qspi_wait_status(dev, QSPI_QSPISTATUS_IDLE, true);

	if (flush_rx) {
		mspm_qspi_write(dev, QSPI_QSPIFIFOCTL, QSPI_QSPIFIFOCTL_RXFLUSH);
		if (ret == 0) {
			ret = mspm_qspi_wait_status(dev, QSPI_QSPISTATUS_RXFIFOE, true);
		}
		if (ret == 0) {
			ret = mspm_qspi_wait_status(dev, QSPI_QSPISTATUS_STALL, false);
		}
	}

	mspm_qspi_write(dev, QSPI_QSPICSCTL, 0U);

	return ret;
}

static int mspm_qspi_run_frame(const struct device *dev, uint32_t ctl0, uint32_t ctl1,
			       uint32_t timeout_us, bool wait_stall, bool unbounded)
{
	struct mspi_mspm_data *data = dev->data;
	uint32_t imask = QSPI_INT_TX | ((data->frame.rx_len != 0U) ? QSPI_INT_RX : 0U);
	bool aborted = false;
	int end_ret;
	int ret;

	if ((mspm_qspi_read(dev, QSPI_QSPISTATUS) & QSPI_QSPISTATUS_IDLE) == 0U) {
		LOG_ERR("controller not idle (status 0x%08x)",
			mspm_qspi_read(dev, QSPI_QSPISTATUS));
		return -EBUSY;
	}

	sys_clear_bits(DEVICE_MMIO_GET(dev) + QSPI_CTL1, QSPI_CTL1_ENABLE);
	mspm_qspi_write(dev, QSPI_QSPICTL0, ctl0);
	mspm_qspi_write(dev, QSPI_QSPICTL1, ctl1);
	sys_set_bits(DEVICE_MMIO_GET(dev) + QSPI_CTL1, QSPI_CTL1_ENABLE);
	mspm_qspi_write(dev, QSPI_QSPIFIFOCTL, QSPI_QSPIFIFOCTL_RXFLUSH | QSPI_QSPIFIFOCTL_TXFLUSH);

	k_sem_reset(&data->done_sem);

	mspm_qspi_write(dev, QSPI_ICLR, QSPI_INT_ALL);
	mspm_qspi_write(dev, QSPI_IMASK, imask);
	mspm_qspi_write(dev, QSPI_ISET, QSPI_INT_TX);

	ret = mspm_qspi_wait_done(dev, timeout_us);
	if (ret < 0) {
		mspm_qspi_write(dev, QSPI_IMASK, 0U);
		LOG_ERR("transfer timeout (status 0x%08x)", mspm_qspi_read(dev, QSPI_QSPISTATUS));
		wait_stall = false;
		unbounded = true;
		aborted = true;
	}

	if (wait_stall) {
		ret = mspm_qspi_wait_status(dev, QSPI_QSPISTATUS_STALL, true);
	}

	end_ret = mspm_qspi_end_frame(dev, unbounded, aborted);

	return (ret != 0) ? ret : end_ret;
}

static void mspm_qspi_frame_prepare(const struct device *dev, const struct mspi_xfer *xfer,
				    const struct mspi_xfer_packet *packet, bool with_cmd)
{
	struct mspi_mspm_data *data = dev->data;
	struct qspi_frame *frame = &data->frame;

	frame->hdr_len = 0;
	frame->hdr_pos = 0;
	frame->tx_buf = NULL;
	frame->tx_len = 0;
	frame->rx_buf = NULL;
	frame->rx_len = 0;

	if (with_cmd) {
		frame->hdr[frame->hdr_len++] = (uint8_t)packet->cmd;
	}

	for (uint8_t i = xfer->addr_length; i > 0U; i--) {
		frame->hdr[frame->hdr_len++] = (uint8_t)(packet->address >> (8U * (i - 1U)));
	}

	if (packet->dir == MSPI_TX) {
		frame->tx_buf = packet->data_buf;
		frame->tx_len = packet->num_bytes;
	} else {
		frame->rx_buf = packet->data_buf;
		frame->rx_len = packet->num_bytes;
	}
}

static uint32_t mspm_qspi_timeout_us(const struct device *dev, const struct mspi_xfer *xfer,
				     uint32_t num_bytes)
{
	struct mspi_mspm_data *data = dev->data;
	uint64_t byte_us =
		DIV_ROUND_UP(8U * USEC_PER_SEC, data->sclk_rate) + QSPI_ISR_BYTE_ALLOWANCE_US;
	uint64_t timeout_us = (uint64_t)xfer->timeout * USEC_PER_MSEC +
			      ((uint64_t)num_bytes + QSPI_HDR_MAX) * byte_us;

	return (uint32_t)MIN(timeout_us, UINT32_MAX);
}

static int mspm_qspi_data_format(enum mspi_io_mode io_mode, uint32_t *format)
{
	switch (io_mode) {
	case MSPI_IO_MODE_SINGLE:
		*format = QSPI_QSPICTL0_FORMAT_SSS;
		break;
	case MSPI_IO_MODE_DUAL_1_1_2:
		*format = QSPI_QSPICTL0_FORMAT_SSD;
		break;
	case MSPI_IO_MODE_DUAL_1_2_2:
		*format = QSPI_QSPICTL0_FORMAT_SDD;
		break;
	case MSPI_IO_MODE_QUAD_1_1_4:
		*format = QSPI_QSPICTL0_FORMAT_SSQ;
		break;
	case MSPI_IO_MODE_QUAD_1_4_4:
		*format = QSPI_QSPICTL0_FORMAT_SQQ;
		break;
	case MSPI_IO_MODE_QUAD:
		*format = QSPI_QSPICTL0_FORMAT_QQQ;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int mspm_qspi_half_duplex_ctl0(enum mspi_io_mode io_mode, uint32_t *ctl0)
{
	uint32_t format;

	switch (io_mode) {
	case MSPI_IO_MODE_SINGLE:
		format = QSPI_QSPICTL0_FORMAT_SPI_HALF;
		break;
	case MSPI_IO_MODE_QUAD:
		format = QSPI_QSPICTL0_FORMAT_QPI_HALF;
		break;
	default:
		return -ENOTSUP;
	}

	*ctl0 = FIELD_PREP(QSPI_QSPICTL0_FORMAT, format) |
		FIELD_PREP(QSPI_QSPICTL0_DSIZE, QSPI_QSPICTL0_DSIZE_8BIT);

	return 0;
}

static int mspm_qspi_config_frame(const struct device *dev, const struct mspi_xfer *xfer,
				  const struct mspi_xfer_packet *packet)
{
	struct mspi_mspm_data *data = dev->data;
	uint32_t tx_count = 1U + xfer->addr_length + packet->num_bytes;
	uint32_t ctl0;

	if (mspm_qspi_half_duplex_ctl0(data->io_mode, &ctl0) < 0) {
		LOG_ERR("TX only supported in 1-1-1 or 4-4-4 mode");
		return -ENOTSUP;
	}

	if (tx_count > QSPI_TXCOUNT_MAX) {
		return -EINVAL;
	}

	mspm_qspi_frame_prepare(dev, xfer, packet, true);

	/* The controller stalls once TXCOUNT bytes have been shifted out. */
	return mspm_qspi_run_frame(dev, ctl0, FIELD_PREP(QSPI_QSPICTL1_TXCOUNT, tx_count),
				   mspm_qspi_timeout_us(dev, xfer, tx_count), true, false);
}

static int mspm_qspi_status_frame(const struct device *dev, const struct mspi_xfer *xfer,
				  const struct mspi_xfer_packet *packet)
{
	struct mspi_mspm_data *data = dev->data;
	uint32_t ctl0;

	if (mspm_qspi_half_duplex_ctl0(data->io_mode, &ctl0) < 0) {
		LOG_ERR("command read only supported in 1-1-1 or 4-4-4 mode");
		return -ENOTSUP;
	}

	if (packet->num_bytes > QSPI_RXCOUNT_MAX) {
		return -EINVAL;
	}

	mspm_qspi_frame_prepare(dev, xfer, packet, true);

	return mspm_qspi_run_frame(dev, ctl0,
				   FIELD_PREP(QSPI_QSPICTL1_TXCOUNT, 1U) |
					   FIELD_PREP(QSPI_QSPICTL1_RXCOUNT, packet->num_bytes) |
					   QSPI_QSPICTL1_PREFETCH,
				   mspm_qspi_timeout_us(dev, xfer, packet->num_bytes), false,
				   false);
}

static int mspm_qspi_data_frame(const struct device *dev, const struct mspi_xfer *xfer,
				const struct mspi_xfer_packet *packet)
{
	struct mspi_mspm_data *data = dev->data;
	bool unbounded = packet->num_bytes > QSPI_RXCOUNT_MAX;
	uint32_t format;
	uint32_t ctl0;
	uint32_t ctl1;
	int ret;

	ret = mspm_qspi_data_format(data->io_mode, &format);
	if (ret < 0) {
		return ret;
	}

	if (xfer->addr_length != 3U && xfer->addr_length != 4U) {
		return -ENOTSUP;
	}

	if (xfer->rx_dummy > QSPI_DUMMY_MAX) {
		LOG_ERR("unsupported number of dummy cycles: %u", xfer->rx_dummy);
		return -ENOTSUP;
	}

	ctl0 = FIELD_PREP(QSPI_QSPICTL0_FORMAT, format) |
	       FIELD_PREP(QSPI_QSPICTL0_CMDBYTE, (uint8_t)packet->cmd) |
	       FIELD_PREP(QSPI_QSPICTL0_DUMMYCLK, xfer->rx_dummy) |
	       FIELD_PREP(QSPI_QSPICTL0_DSIZE, QSPI_QSPICTL0_DSIZE_8BIT) |
	       ((xfer->addr_length == 4U) ? QSPI_QSPICTL0_ADDRMODE_4B : 0U);

	ctl1 = FIELD_PREP(QSPI_QSPICTL1_TXCOUNT, xfer->addr_length) |
	       FIELD_PREP(QSPI_QSPICTL1_RXCOUNT, unbounded ? 0U : packet->num_bytes) |
	       QSPI_QSPICTL1_PREFETCH;

	/* The instruction comes from QSPICMDBYTE, only the address is queued. */
	mspm_qspi_frame_prepare(dev, xfer, packet, false);

	return mspm_qspi_run_frame(dev, ctl0, ctl1,
				   mspm_qspi_timeout_us(dev, xfer, packet->num_bytes), unbounded,
				   unbounded);
}

static int mspm_qspi_xfer_packet(const struct device *dev, const struct mspi_xfer *xfer,
				 const struct mspi_xfer_packet *packet)
{
	if (packet->num_bytes != 0U && packet->data_buf == NULL) {
		return -EINVAL;
	}

	if (packet->dir == MSPI_TX) {
		return mspm_qspi_config_frame(dev, xfer, packet);
	}

	if (packet->num_bytes == 0U) {
		return -EINVAL;
	}

	if (xfer->addr_length == 0U) {
		if (xfer->rx_dummy != 0U) {
			return -ENOTSUP;
		}
		return mspm_qspi_status_frame(dev, xfer, packet);
	}

	return mspm_qspi_data_frame(dev, xfer, packet);
}

static int mspm_qspi_set_freq(const struct device *dev, uint32_t freq)
{
	struct mspi_mspm_data *data = dev->data;
	uint32_t scr;

	if (freq == 0U) {
		return -EINVAL;
	}

	freq = MIN(freq, QSPI_MAX_SCLK_HZ);
	freq = MIN(freq, data->clk_rate / 2U);

	/* SCLK = QSPI clock / ((SCR + 1) * 2) */
	scr = DIV_ROUND_UP(data->clk_rate, 2U * freq) - 1U;
	if (scr > QSPI_SCR_MAX) {
		LOG_ERR("frequency %u Hz too low", freq);
		return -EINVAL;
	}

	sys_clear_bits(DEVICE_MMIO_GET(dev) + QSPI_CTL1, QSPI_CTL1_ENABLE);
	mspm_qspi_write(dev, QSPI_CLKCTL,
			FIELD_PREP(QSPI_CLKCTL_SCR, scr) |
				FIELD_PREP(QSPI_CLKCTL_DSAMPLE, data->rx_sample_delay));

	data->sclk_rate = data->clk_rate / (2U * (scr + 1U));
	LOG_DBG("SCLK %u Hz (requested %u Hz)", data->sclk_rate, freq);

	return 0;
}

static int mspm_qspi_set_cpp(const struct device *dev, enum mspi_cpp_mode cpp)
{
	uint32_t ctl0 = mspm_qspi_read(dev, QSPI_CTL0) & ~(QSPI_CTL0_SPO | QSPI_CTL0_SPH);

	/* Only modes 0 and 3 are supported by the controller. */
	switch (cpp) {
	case MSPI_CPP_MODE_0:
		break;
	case MSPI_CPP_MODE_3:
		ctl0 |= QSPI_CTL0_SPO | QSPI_CTL0_SPH;
		break;
	default:
		return -ENOTSUP;
	}

	sys_clear_bits(DEVICE_MMIO_GET(dev) + QSPI_CTL1, QSPI_CTL1_ENABLE);
	mspm_qspi_write(dev, QSPI_CTL0, ctl0);

	return 0;
}

static int mspm_qspi_set_ce(const struct device *dev, uint8_t ce_num)
{
	uint32_t ctl0;

	if (ce_num > QSPI_CE_MAX) {
		return -EINVAL;
	}

	ctl0 = mspm_qspi_read(dev, QSPI_CTL0) & ~QSPI_CTL0_CSSEL;
	ctl0 |= FIELD_PREP(QSPI_CTL0_CSSEL, ce_num);

	sys_clear_bits(DEVICE_MMIO_GET(dev) + QSPI_CTL1, QSPI_CTL1_ENABLE);
	mspm_qspi_write(dev, QSPI_CTL0, ctl0);

	return 0;
}

static int mspm_qspi_apply_dev_config(const struct device *dev,
				      const enum mspi_dev_cfg_mask param_mask,
				      const struct mspi_dev_cfg *cfg)
{
	struct mspi_mspm_data *data = dev->data;
	uint32_t format;
	int ret;

	if ((param_mask & MSPI_DEVICE_CONFIG_ENDIAN) != 0U && cfg->endian != MSPI_XFER_BIG_ENDIAN) {
		LOG_ERR("only big endian transfers are supported");
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_CE_POL) != 0U &&
	    cfg->ce_polarity != MSPI_CE_ACTIVE_LOW) {
		LOG_ERR("only active low chip select is supported");
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_MEM_BOUND) != 0U && cfg->mem_boundary != 0U) {
		LOG_ERR("memory boundary splitting is not supported");
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_BREAK_TIME) != 0U && cfg->time_to_break != 0U) {
		LOG_ERR("chip select break time is not supported");
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_DQS) != 0U && cfg->dqs_enable) {
		LOG_ERR("DQS is not supported");
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_DATA_RATE) != 0U &&
	    cfg->data_rate != MSPI_DATA_RATE_SINGLE) {
		LOG_ERR("only single data rate is supported");
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_CMD_LEN) != 0U && cfg->cmd_length > 1U) {
		LOG_ERR("unsupported command length: %u (max 1)", cfg->cmd_length);
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_ADDR_LEN) != 0U && cfg->addr_length != 0U &&
	    cfg->addr_length != 3U && cfg->addr_length != QSPI_ADDR_MAX) {
		LOG_ERR("unsupported address length: %u (0, 3 or 4)", cfg->addr_length);
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_RX_DUMMY) != 0U && cfg->rx_dummy > QSPI_DUMMY_MAX) {
		LOG_ERR("unsupported RX dummy cycles: %u (max 15)", cfg->rx_dummy);
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_TX_DUMMY) != 0U && cfg->tx_dummy != 0U) {
		LOG_ERR("TX dummy cycles are not supported");
		return -ENOTSUP;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0U) {
		if (mspm_qspi_data_format(cfg->io_mode, &format) < 0) {
			LOG_ERR("unsupported IO mode: %d", cfg->io_mode);
			return -ENOTSUP;
		}
		data->io_mode = cfg->io_mode;
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_CE_NUM) != 0U) {
		ret = mspm_qspi_set_ce(dev, cfg->ce_num);
		if (ret < 0) {
			return ret;
		}
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_CPP) != 0U) {
		ret = mspm_qspi_set_cpp(dev, cfg->cpp);
		if (ret < 0) {
			LOG_ERR("unsupported clock polarity/phase: %d", cfg->cpp);
			return ret;
		}
	}

	if ((param_mask & MSPI_DEVICE_CONFIG_FREQUENCY) != 0U && cfg->freq != data->freq) {
		if (cfg->freq > data->max_freq) {
			LOG_ERR("frequency %u Hz above controller maximum %u Hz", cfg->freq,
				data->max_freq);
			return -ENOTSUP;
		}

		ret = mspm_qspi_set_freq(dev, cfg->freq);
		if (ret < 0) {
			return ret;
		}
		data->freq = cfg->freq;
	}

	return 0;
}

static int mspm_qspi_hw_init(const struct device *dev, uint32_t max_freq)
{
	const struct mspi_mspm_config *config = dev->config;
	struct mspi_mspm_data *data = dev->data;
	int ret;

	/* Power up the peripheral. */
	mspm_qspi_write(dev, QSPI_RSTCTL,
			QSPI_RSTCTL_KEY | QSPI_RSTCTL_RESETSTKYCLR | QSPI_RSTCTL_RESETASSERT);
	mspm_qspi_write(dev, QSPI_PWREN, QSPI_PWREN_KEY | QSPI_PWREN_ENABLE);
	msp_delay_peripheral_startup();

	/* Undivided bus clock (MCLK) as functional clock. */
	mspm_qspi_write(dev, QSPI_CLKSEL, QSPI_CLKSEL_SYSCLK);
	mspm_qspi_write(dev, QSPI_CLKDIV, FIELD_PREP(QSPI_CLKDIV_RATIO, 0U));

	mspm_qspi_write(dev, QSPI_IMASK, 0U);
	mspm_qspi_write(dev, QSPI_ICLR, QSPI_INT_ALL);
	mspm_qspi_write(dev, QSPI_IFLS,
			FIELD_PREP(QSPI_IFLS_TXIFLSEL, QSPI_IFLS_IFLSEL_LEVEL_ONE) |
				FIELD_PREP(QSPI_IFLS_RXIFLSEL, QSPI_IFLS_IFLSEL_LEVEL_ONE));

	mspm_qspi_write(dev, QSPI_CTL1, QSPI_CTL1_CP | QSPI_CTL1_MSB);
	mspm_qspi_write(dev, QSPI_QSPITIMING, 0U);
	mspm_qspi_write(dev, QSPI_QSPICSCTL, 0U);

	data->io_mode = MSPI_IO_MODE_SINGLE;
	data->max_freq = max_freq;
	data->rx_sample_delay = config->rx_sample_delay;

	ret = mspm_qspi_set_freq(dev, max_freq);
	if (ret < 0) {
		return ret;
	}
	data->freq = max_freq;

	return 0;
}

static int mspm_qspi_config(const struct mspi_dt_spec *spec)
{
	const struct mspi_cfg *cfg = &spec->config;
	struct mspi_mspm_data *data = spec->bus->data;
	int ret;

	if (cfg->op_mode != MSPI_OP_MODE_CONTROLLER) {
		LOG_ERR("only controller mode is supported");
		return -ENOTSUP;
	}

	if (cfg->duplex != MSPI_HALF_DUPLEX) {
		LOG_ERR("only half duplex mode is supported");
		return -ENOTSUP;
	}

	if (cfg->dqs_support) {
		LOG_ERR("DQS is not supported");
		return -ENOTSUP;
	}

	if (cfg->num_ce_gpios != 0U || cfg->sw_multi_periph) {
		LOG_ERR("software controlled chip select is not supported");
		return -ENOTSUP;
	}

	if (cfg->num_periph > QSPI_CE_MAX + 1U) {
		LOG_ERR("too many peripherals: %u", cfg->num_periph);
		return -ENOTSUP;
	}

	/* On re-initialization wait for the current owner to release the bus. */
	if (cfg->re_init &&
	    k_mutex_lock(&data->bus_lock, K_MSEC(CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE)) < 0) {
		return -EBUSY;
	}

	ret = mspm_qspi_hw_init(spec->bus, cfg->max_freq);
	data->dev_id = NULL;

	if (cfg->re_init) {
		(void)k_mutex_unlock(&data->bus_lock);
	}

	return ret;
}

static int mspm_qspi_dev_config(const struct device *dev, const struct mspi_dev_id *dev_id,
				const enum mspi_dev_cfg_mask param_mask,
				const struct mspi_dev_cfg *cfg)
{
	struct mspi_mspm_data *data = dev->data;
	int ret;

	if (dev_id == NULL) {
		return -EINVAL;
	}

	if (dev_id != data->dev_id) {
		if (k_mutex_lock(&data->bus_lock,
				 K_MSEC(CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE)) < 0) {
			LOG_ERR("controller is in use by another device");
			return -EBUSY;
		}

		data->dev_id = dev_id;
	}

	if (param_mask == MSPI_DEVICE_CONFIG_NONE) {
		return 0;
	}

	(void)k_sem_take(&data->ctx_lock, K_FOREVER);
	ret = mspm_qspi_apply_dev_config(dev, param_mask, cfg);
	k_sem_give(&data->ctx_lock);

	if (ret < 0) {
		data->dev_id = NULL;
		(void)k_mutex_unlock(&data->bus_lock);
	}

	return ret;
}

static int mspm_qspi_get_channel_status(const struct device *dev, uint8_t ch)
{
	struct mspi_mspm_data *data = dev->data;
	int ret = 0;

	ARG_UNUSED(ch);

	(void)k_sem_take(&data->ctx_lock, K_FOREVER);

	if ((mspm_qspi_read(dev, QSPI_QSPISTATUS) & QSPI_QSPISTATUS_IDLE) == 0U) {
		ret = -EBUSY;
	} else if (data->dev_id != NULL) {
		data->dev_id = NULL;
		ret = k_mutex_unlock(&data->bus_lock);
	}

	k_sem_give(&data->ctx_lock);

	return ret;
}

static int mspm_qspi_transceive(const struct device *dev, const struct mspi_dev_id *dev_id,
				const struct mspi_xfer *xfer)
{
	struct mspi_mspm_data *data = dev->data;
	int ret = 0;

	if (dev_id == NULL || dev_id != data->dev_id) {
		LOG_ERR("controller is not configured for this device");
		return -ESTALE;
	}

	if (xfer->xfer_mode == MSPI_MEMMAP) {
		LOG_DBG("memory mapped transfers are not supported");
		return -ENOTSUP;
	}

	if (xfer->async || xfer->xfer_mode != MSPI_PIO) {
		LOG_ERR("only synchronous PIO transfers are supported");
		return -ENOTSUP;
	}

	if (xfer->cmd_length != 1U || xfer->tx_dummy != 0U) {
		LOG_ERR("only 1 byte commands without TX dummy cycles are supported");
		return -ENOTSUP;
	}

	if (xfer->addr_length > QSPI_ADDR_MAX) {
		LOG_ERR("unsupported address length: %u", xfer->addr_length);
		return -ENOTSUP;
	}

	/* Chip select is always released at the end of each packet. */
	if (xfer->hold_ce) {
		LOG_ERR("holding chip select between packets is not supported");
		return -ENOTSUP;
	}

	if (xfer->num_packet == 0U || xfer->packets == NULL) {
		return -EINVAL;
	}

	(void)k_sem_take(&data->ctx_lock, K_FOREVER);

	for (uint32_t i = 0U; i < xfer->num_packet && ret == 0; i++) {
		ret = mspm_qspi_xfer_packet(dev, xfer, &xfer->packets[i]);
	}

	k_sem_give(&data->ctx_lock);

	return ret;
}

#if defined(CONFIG_MSPI_TIMING)
static int mspm_qspi_timing_config(const struct device *dev, const struct mspi_dev_id *dev_id,
				   const uint32_t param_mask, void *timing_cfg)
{
	struct mspi_mspm_data *data = dev->data;
	const struct mspi_ti_mspm_timing_cfg *timing = timing_cfg;
	uint32_t clkctl;

	/* The caller has no controller specific parameters to apply. */
	if (param_mask == MSPI_TIMING_PARAM_DUMMY) {
		return 0;
	}

	if ((param_mask & ~(uint32_t)MSPI_TI_MSPM_TIMING_PARAM_RX_SAMPLE_DELAY) != 0U ||
	    timing == NULL) {
		return -ENOTSUP;
	}

	if (timing->rx_sample_delay > FIELD_GET(QSPI_CLKCTL_DSAMPLE, QSPI_CLKCTL_DSAMPLE)) {
		LOG_ERR("unsupported RX sample delay: %u", timing->rx_sample_delay);
		return -EINVAL;
	}

	if (dev_id == NULL || dev_id != data->dev_id) {
		LOG_ERR("controller is not configured for this device");
		return -ESTALE;
	}

	(void)k_sem_take(&data->ctx_lock, K_FOREVER);

	data->rx_sample_delay = timing->rx_sample_delay;

	clkctl = mspm_qspi_read(dev, QSPI_CLKCTL) & ~QSPI_CLKCTL_DSAMPLE;
	clkctl |= FIELD_PREP(QSPI_CLKCTL_DSAMPLE, data->rx_sample_delay);
	sys_clear_bits(DEVICE_MMIO_GET(dev) + QSPI_CTL1, QSPI_CTL1_ENABLE);
	mspm_qspi_write(dev, QSPI_CLKCTL, clkctl);

	k_sem_give(&data->ctx_lock);

	return 0;
}
#endif /* CONFIG_MSPI_TIMING */

static int mspm_qspi_init(const struct device *dev)
{
	const struct mspi_mspm_config *config = dev->config;
	struct mspi_mspm_data *data = dev->data;
	const struct mspi_dt_spec spec = {
		.bus = dev,
		.config = config->mspicfg,
	};
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	if (!device_is_ready(config->clk_dev)) {
		LOG_ERR("clock controller not ready");
		return -ENODEV;
	}

	ret = clock_control_get_rate(config->clk_dev, (clock_control_subsys_t)&config->clk_sys,
				     &data->clk_rate);
	if (ret < 0) {
		LOG_ERR("failed to get clock rate: %d", ret);
		return ret;
	}

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("functional clock %u Hz", data->clk_rate);

	ret = mspm_qspi_config(&spec);
	if (ret < 0) {
		return ret;
	}

	config->irq_config_func();

	return 0;
}

static DEVICE_API(mspi, mspi_mspm_driver_api) = {
	.config = mspm_qspi_config,
	.dev_config = mspm_qspi_dev_config,
	.get_channel_status = mspm_qspi_get_channel_status,
	.transceive = mspm_qspi_transceive,
#if defined(CONFIG_MSPI_TIMING)
	.timing_config = mspm_qspi_timing_config,
#endif
};

#define MSPI_MSPM_CONFIG(n)                                                                        \
	{                                                                                          \
		.op_mode = MSPI_OP_MODE_CONTROLLER,                                                \
		.duplex = MSPI_HALF_DUPLEX,                                                        \
		.dqs_support = false,                                                              \
		.sw_multi_periph = DT_INST_PROP(n, software_multiperipheral),                      \
		.num_periph = DT_INST_CHILD_NUM(n),                                                \
		.max_freq = DT_INST_PROP(n, clock_frequency),                                      \
	}

#define MSPI_MSPM_INIT(n)                                                                          \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static void mspm_qspi_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), mspm_qspi_isr,              \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static const struct mspi_mspm_config mspi_mspm_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                  \
		.clk_sys = {.clk = DT_INST_CLOCKS_CELL(n, clk)},                                   \
		.irq_config_func = mspm_qspi_irq_config_##n,                                       \
		.rx_sample_delay = DT_INST_PROP(n, ti_sample_delay),                               \
		.mspicfg = MSPI_MSPM_CONFIG(n),                                                    \
	};                                                                                         \
                                                                                                   \
	static struct mspi_mspm_data mspi_mspm_data_##n = {                                        \
		.bus_lock = Z_MUTEX_INITIALIZER(mspi_mspm_data_##n.bus_lock),                      \
		.ctx_lock = Z_SEM_INITIALIZER(mspi_mspm_data_##n.ctx_lock, 1, 1),                  \
		.done_sem = Z_SEM_INITIALIZER(mspi_mspm_data_##n.done_sem, 0, 1),                  \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, mspm_qspi_init, NULL, &mspi_mspm_data_##n, &mspi_mspm_config_##n, \
			      POST_KERNEL, CONFIG_MSPI_INIT_PRIORITY, &mspi_mspm_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MSPI_MSPM_INIT)
