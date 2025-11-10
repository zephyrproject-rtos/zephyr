/*
 * SPDX-FileCopyrightText: Copyright (c) 2025-2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Microchip QSPI G1 MSPI controller driver.
 *
 * The QSPI has two engines, selected with CTRLB.MODE:
 * - Serial memory mode (MODE = MEMORY): a frame is one 8-bit instruction, no
 *   address or a 24/32-bit one, 0-31 dummy cycles (INSTRFRAME.DUMMYLEN) and
 *   data on 1, 2 or 4 lines (INSTRFRAME.WIDTH). CPP mode 0 only.
 * - SPI mode (MODE = SPI): byte transfers on MOSI/MISO at single data rate,
 *   any CPP mode (BAUD.CPOL/CPHA).
 *
 * The driver picks the engine per transfer (qspi_select_engine()):
 * - A CPP mode 0 child rests in serial memory mode and uses it for every
 *   transfer that fits (qspi_xfer_fits_serial()).
 * - A transfer that does not fit (e.g. a 2-byte command) runs in SPI mode for
 *   that transfer only, if the child is MSPI_IO_MODE_SINGLE and
 *   MSPI_DATA_RATE_SINGLE; CTRLB.MODE is written back when it ends
 *   (qspi_restore_resting_mode()).
 * - A child in any other CPP mode rests in SPI mode and must be single-line SDR.
 * - A transfer no engine can carry returns -ENOTSUP before a register is written.
 */

#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mchp_clock_control.h>

#include <soc.h>

#include "mspi_mchp_qspi_g1.h"

/* Timeout and polling constants */
#define TIMEOUT_VALUE_US		1000
#define TIMEOUT_VALUE_TWO_SEC		2000000
#define DELAY_US			2
#define QSPI_EXTENDED_TIMEOUT_US	(10 * TIMEOUT_VALUE_US)
#define CLOCK_FREQ_RETRY_COUNT		4
#define CLOCK_FREQ_POLL_INTERVAL_MS	100

/* Hardware limits */
#define QSPI_BAUD_MAX			255
#define QSPI_DUMMY_MAX			0x1F
#define QSPI_CMD_1BYTE_MAX		0xFF
#define QSPI_CMD_2BYTE_MAX		0xFFFF
#define QSPI_MEM_BOUNDARY_MAX		0x01000000
#define QSPI_ADDR_3_BYTE_MAX		0x00FFFFFF
#define QSPI_DUMMY_CYCLE_BYTE		0xFF
#define QSPI_RX_CLOCK_BYTE		0xFF
#define QSPI_MAX_CHANNEL_NUM		1
#define QSPI_CMD_BYTE_SHIFT		8
#define QSPI_POWERUP_WAIT_US		150
/* CTRLB.DLYCS when devicetree gives none: 6 / CLK_QSPI_AHB = 50 ns at 120 MHz.
 * The SST26VF064B needs CE# high for at least 25 ns (TCPH, at 40 MHz SCK).
 */
#define QSPI_DLYCS_DEFAULT		6
#define MSPI_BITS_ROUND_MASK		(BITS_PER_BYTE - 1)
#define INSTRFRAME_CACHED_MASK		(QSPI_INSTRFRAME_WIDTH_Msk | \
					 QSPI_INSTRFRAME_ADDRLEN_Msk | \
					 QSPI_INSTRFRAME_DDREN_Msk)

#define DT_DRV_COMPAT microchip_qspi_g1_mspi
#include <zephyr/devicetree.h>

#include <errno.h>

LOG_MODULE_REGISTER(microchip_qspi_g1_mspi, CONFIG_MSPI_LOG_LEVEL);

/*
 * Per-packet async timeout in milliseconds when xfer->timeout is 0 (not set).
 * An explicit timeout above CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE is
 * rejected with -EFAULT, but this default is deliberately larger so a long
 * SPI-mode packet does not time out. A packet holds ctx.lock until it
 * completes or this timer fires, so a config call made meanwhile (see
 * QSPI_CFG_LOCK_TIMEOUT) can return -EBUSY although the bus frees up later;
 * the caller should retry.
 */
#define MSPI_DEFAULT_TIMEOUT_MS  1000

/* Get effective timeout - use default if user specified 0 */
#define MSPI_EFFECTIVE_TIMEOUT(user_timeout) \
	((user_timeout) == 0 ? MSPI_DEFAULT_TIMEOUT_MS : (user_timeout))

/*
 * How long dev_config, timing_config, mspi_config, memmap_config,
 * scramble_config and register_callback wait for a running transfer to release
 * ctx.lock before returning -EBUSY. A user callback runs with ctx.lock held, so
 * a config call made from a callback returns -EBUSY after this time instead of
 * blocking the workqueue forever.
 */
#define QSPI_CFG_LOCK_TIMEOUT	K_MSEC(CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE)

#define CLOCK_NODE DT_NODELABEL(clock)

typedef void (*irq_config_func_t)(const struct device *dev);
static int mspi_mchp_qspi_init(const struct device *controller);

/* Forward declarations for async work handlers */
static void mspi_async_timeout_timer_handler(struct k_timer *timer);
static void mspi_async_timeout_work_handler(struct k_work *work);
static void mspi_async_packet_work_handler(struct k_work *work);
static int mspi_start_next_packet(const struct device *dev);

/* Forward declarations for assert/de-assert */
static int gpio_cs_assert(const struct device *controller, uint16_t dev_idx);
static int gpio_cs_deassert(const struct device *controller, uint16_t dev_idx);

/* Enums */

enum mspi_data_rate_t {
	MCHP_HAL_MSPI_DATA_RATE_SDR = 0,
	MCHP_HAL_MSPI_DATA_RATE_DDR = 1,
};

enum mchp_hal_mspi_instr_e {
	MCHP_HAL_MSPI_CMD_1_BYTE = 1,
	MCHP_HAL_MSPI_CMD_2_BYTE = 2
};

enum mchp_hal_mspi_addr {
	MCHP_HAL_MSPI_ADDR_3_BYTE = 3,
	MCHP_HAL_MSPI_ADDR_4_BYTE = 4
};

/* Structs */

struct mchp_qspi_reg_config {
	qspi_registers_t *regs;
	uint32_t pads;
};

/*
 * Saved state of one child (flash) device, one entry per chip select.
 *
 * baud_reg/ctrlb_reg/instrframe_bits are a copy of the QSPI controller's own
 * registers (BAUD, CTRLB, INSTRFRAME) as configured for talking to this child.
 * The copy is taken at the end of every successful configuration and loaded
 * back into the controller when the driver switches to this child. While
 * ctx.lock is free, the controller registers equal the active child's copy.
 *
 * cpp/io_mode/data_rate are the child's configured settings. They are seeded
 * from devicetree and updated only after a configuration succeeded. The engine
 * choice (serial memory mode or SPI mode) is made from these, never by reading
 * CTRLB.MODE, BAUD.CPOL/CPHA or INSTRFRAME.WIDTH/DDREN back from the controller.
 */
struct mspi_mchp_cached_hw_cfg {
	uint32_t baud_reg;
	uint32_t ctrlb_reg;
	uint32_t instrframe_bits;
	enum mspi_cpp_mode cpp;
	enum mspi_io_mode io_mode;
	enum mspi_data_rate data_rate;
	bool is_configured;
};

struct mchp_mspi_clock {
	/* Main clock subsystem. */
	clock_control_subsys_t mclk_apb;
	clock_control_subsys_t mclk_ahb;
	clock_control_subsys_t mclk_ahb2x;
};

/*
 * Description of a child device connected to the QSPI peripheral.
 *
 * This structure contains the static configuration parameters for a child
 * device connected to the QSPI peripheral.
 */
struct mspi_child_desc {
	uint16_t cs;          /* Chip-select index */
};

/*
 * A ready-to-apply config derived from DT (maps to your mspi_dev_cfg)
 */
struct mspi_child_cfg {
	struct mspi_dev_id id;
	struct mspi_dev_cfg cfg;
	uint8_t dlybs;   /* Delay before SCK (BAUD.DLYBS) */
	uint8_t dlycs;   /* Min inactive CS delay (CTRLB.DLYCS) */
	uint8_t dlybct;  /* Delay between transfers (CTRLB.DLYBCT) */
};

/*
 * Run-time data structure for the QSPI.
 *
 * This structure contains the Run-time data parameters for the QSPI
 * peripheral.
 */
struct mspi_context {
	const struct mspi_dev_id *owner;
	struct mspi_xfer xfer;
	int packets_done;
	mspi_callback_handler_t callback;
	struct mspi_callback_context *callback_ctx;
	bool asynchronous;
	struct k_sem lock;
};

/*
 * Device PIO transfer structure for the QSPI.
 *
 * This structure contains the Run-time data parameters for the QSPI
 * peripheral.
 */
struct mchp_hal_mspi_pio_transfer {
	enum mspi_xfer_direction direction;
	bool send_addr;
	uint8_t addrlen;
	uint32_t device_addr;
	uint8_t device_instr;
	uint8_t rx_dummy;
	uint8_t tx_dummy;
};

struct mchp_hal_spi_pio_transfer {
	/* SPI mode */
	void *tx_buffer;
	void *rx_buffer;
	uint8_t addrlen;
	size_t tx_size;
	size_t rx_size;
	size_t rx_buffer_bytes;
	size_t rx_count;
	size_t tx_count;
	size_t blocks;
	size_t dummy_bytes;
	size_t dummy_bytes_fix;
	size_t rx_drop;
	bool transfer_is_busy;
	uint8_t cmd_bytes_remaining;
};

/*
 * Static configuration structure for the QSPI.
 *
 * This structure contains the static configuration parameters for the QSPI
 * peripheral.
 */
struct mspi_sam_qspi_cfg {
	struct mchp_qspi_reg_config reg_cfg;
	uint32_t reg_size;
	struct mspi_cfg mspicfg;
	const struct pinctrl_dev_config *pcfg;

	irq_config_func_t irq_config_func;
	struct mchp_mspi_clock mspi_clock;

	/* children of QSPI module */
	const struct mspi_child_desc *child_desc;
	uint16_t num_children;
	const struct mspi_child_cfg *child_cfg;

	/* GPIO chip selects for multi-device support */
	const struct gpio_dt_spec *ce_gpios;
	uint8_t ce_gpios_len;
	bool sw_multi_periph;

#if defined(CONFIG_MSPI_SCRAMBLE)
	uint32_t scramble_key;
	bool scramble_random_disable;
#endif
};

/*
 * Run-time data structure for the QSPI.
 *
 * This structure contains the Run-time data parameters for the QSPI
 * peripheral.
 */
struct mspi_sam_qspi_data {
	const struct mspi_dev_id *dev_id;
	/* [dev_idx][evt_type]; each cb/ctx pair is written and read only with ctx.lock held */
	mspi_callback_handler_t (*cbs)[MSPI_BUS_EVENT_MAX];
	struct mspi_callback_context *(*cb_ctxs)[MSPI_BUS_EVENT_MAX];
	struct mspi_context ctx;
	/* for SPI mode */
	struct mchp_hal_spi_pio_transfer qspi_obj;

	/* SPI interrupt transfer state */
	bool is_last_byte_xfer_in_progress;

	/* k_work async infrastructure */
	const struct device *dev;		/* For CONTAINER_OF in work handlers */
	struct k_work async_start_work;		/* Starts packet 0 of an async transfer */
	struct k_work async_packet_work;	/* Packet completion work */
	struct k_timer async_timer;		/* Per-transfer timeout */
	struct k_work async_timeout_work;	/* Timeout handler (deferred from timer) */
	struct k_sem async_sync_sem;		/* For sync-mode completion */

	/* Async transfer state */
	bool serial_mode_active;		/* Current transfer mode (serial vs SPI) */
	/* Switch CTRLB.MODE/CSMODE back to the active child's resting engine at transfer end */
	bool restore_resting_mode;
	int async_result;			/* Result from ISR/work chain */

	/* Async race condition coordination flags */
	bool async_packet_complete;		/* Set by ISR when packet completes */
	bool async_timed_out;			/* Set by timeout handler when it runs */

	/* Multi-device support */
	uint16_t active_dev_idx;		/* Currently selected device */
	/* false after a failed switch: the QSPI registers may hold another child's values */
	bool active_regs_valid;
	struct mspi_mchp_cached_hw_cfg *hw_cache;  /* Array[num_children] of cached configs */

#if defined(CONFIG_MSPI_SCRAMBLE)
	struct mspi_scramble_cfg scramble_cfg;	/* Cached runtime scramble state */
#endif

#if defined(CONFIG_MSPI_MEMMAP)
	uint16_t xip_enabled;				/* Bitmap: devices with XIP enabled */
	struct mspi_memmap_cfg *memmap_cfg; /* Per-device config array for memory mapping */
#endif
};

static inline int qspi_swrst(qspi_registers_t *q)
{
	q->QSPI_CTRLA |= QSPI_CTRLA_SWRST_Msk;
	if (WAIT_FOR(((q->QSPI_CTRLA & QSPI_CTRLA_SWRST_Msk) == 0U),
		     QSPI_EXTENDED_TIMEOUT_US, k_busy_wait(DELAY_US)) == 0U) {
		return -ETIMEDOUT;
	}
	return 0;
}

static inline void qspi_set_baud(qspi_registers_t *q, uint32_t baud)
{
	q->QSPI_BAUD = (q->QSPI_BAUD & ~(QSPI_BAUD_BAUD_Msk)) | QSPI_BAUD_BAUD(baud);
}

static inline uint8_t qspi_get_mode(qspi_registers_t *q)
{
	uint8_t phase = (q->QSPI_BAUD & QSPI_BAUD_CPHA_Msk) >> QSPI_BAUD_CPHA_Pos;
	uint8_t polarity = (q->QSPI_BAUD & QSPI_BAUD_CPOL_Msk) >> QSPI_BAUD_CPOL_Pos;

	return (uint8_t)(polarity | (phase << 1));
}

static inline void qspi_set_dummy_bits(qspi_registers_t *q, uint32_t dummy)
{
	q->QSPI_INSTRFRAME = (q->QSPI_INSTRFRAME & ~QSPI_INSTRFRAME_DUMMYLEN_Msk) |
			     QSPI_INSTRFRAME_DUMMYLEN(dummy);
}

static inline void qspi_set_serial_memory_mode(qspi_registers_t *q)
{
	q->QSPI_CTRLB = (q->QSPI_CTRLB & ~((QSPI_CTRLB_CSMODE_Msk) | (QSPI_CTRLB_MODE_Msk))) |
			(QSPI_CTRLB_MODE(QSPI_CTRLB_MODE_MEMORY_Val) |
			 QSPI_CTRLB_CSMODE(QSPI_CTRLB_CSMODE_NORELOAD_Val));
}

static inline void qspi_set_spi_mode(qspi_registers_t *q)
{
	q->QSPI_CTRLB = (q->QSPI_CTRLB & ~((QSPI_CTRLB_CSMODE_Msk) | (QSPI_CTRLB_MODE_Msk))) |
			(QSPI_CTRLB_MODE(QSPI_CTRLB_MODE_SPI_Val) |
			 QSPI_CTRLB_CSMODE(QSPI_CTRLB_CSMODE_LASTXFER_Val));
}

static inline void qspi_set_engine(qspi_registers_t *q, bool serial)
{
	if (serial) {
		qspi_set_serial_memory_mode(q);
	} else {
		qspi_set_spi_mode(q);
	}
}

/* Serial memory mode supports only CPP mode 0, so only such a child rests in it. */
static inline bool qspi_dev_resting_serial(const struct mspi_mchp_cached_hw_cfg *st)
{
	return st->cpp == MSPI_CPP_MODE_0;
}

/*
 * Check whether a transfer can run in serial memory mode (CTRLB.MODE = MEMORY).
 *
 * Serial memory mode sends one 8-bit instruction (INSTRCTRL.INSTR[7:0]), no
 * address or a 24/32-bit one (INSTRFRAME.ADDREN, ADDRLEN) and 0-31 dummy
 * cycles (INSTRFRAME.DUMMYLEN[4:0]). Which dummy count applies depends on the
 * packet's direction, so every packet is checked. A packet whose direction is
 * neither MSPI_RX nor MSPI_TX does not fit.
 *
 * A data packet with an address goes through the QSPI memory window at QSPI_ADDR,
 * which is QSPI_MEM_BOUNDARY_MAX (16 MiB) long, so its last byte must lie below that.
 *
 * Takes xfer (the transfer; packets and num_packet were already checked by
 * mspi_validate_transceive_parameters()).
 *
 * Returns true if every packet of the transfer fits serial memory mode.
 */
static bool qspi_xfer_fits_serial(const struct mspi_xfer *xfer)
{
	if (xfer->cmd_length != MCHP_HAL_MSPI_CMD_1_BYTE) {
		return false;
	}

	if ((xfer->addr_length != 0U) && (xfer->addr_length != MCHP_HAL_MSPI_ADDR_3_BYTE) &&
	    (xfer->addr_length != MCHP_HAL_MSPI_ADDR_4_BYTE)) {
		return false;
	}

	for (uint32_t i = 0U; i < xfer->num_packet; i++) {
		uint16_t dummy;

		if (xfer->packets[i].dir == MSPI_RX) {
			dummy = xfer->rx_dummy;
		} else if (xfer->packets[i].dir == MSPI_TX) {
			dummy = xfer->tx_dummy;
		} else {
			return false;
		}

		if (dummy > QSPI_DUMMY_MAX) {
			return false;
		}

		/* With an address, a data packet reads or writes through the QSPI memory
		 * window at QSPI_ADDR, and the packet address is the offset in it. Without
		 * an address the packet is a register transfer, which does not use the
		 * window. The 64-bit sum cannot wrap.
		 */
		if ((xfer->addr_length != 0U) && (xfer->packets[i].num_bytes != 0U) &&
		    (((uint64_t)xfer->packets[i].address + xfer->packets[i].num_bytes) >
		     QSPI_MEM_BOUNDARY_MAX)) {
			return false;
		}
	}

	return true;
}

/*
 * Choose the engine for one transfer to a child.
 *
 * Serial memory mode supports only CPP mode 0 (BAUD.CPOL = CPHA = 0), so only
 * a CPP mode 0 child uses it, for every transfer that fits
 * (qspi_xfer_fits_serial()). Any other transfer runs in SPI mode
 * (CTRLB.MODE = SPI), which moves data on MOSI/MISO at single data rate only,
 * so it needs a child set to MSPI_IO_MODE_SINGLE and MSPI_DATA_RATE_SINGLE:
 *
 *   CPP 0,   fits                    -> serial memory mode
 *   CPP 0,   doesn't fit, single     -> SPI mode
 *   CPP 0,   doesn't fit, not single -> -ENOTSUP
 *   CPP != 0, single                 -> SPI mode
 *   CPP != 0, not single             -> -ENOTSUP
 *
 * Reads only the child's saved settings and the transfer, never a register.
 *
 * Takes st (the child's saved state), xfer (the transfer) and serial (set to
 * true for serial memory mode, false for SPI mode; written only on success).
 *
 * Returns 0 on success, or -ENOTSUP if neither engine can carry the transfer.
 */
static int qspi_select_engine(const struct mspi_mchp_cached_hw_cfg *st,
			      const struct mspi_xfer *xfer, bool *serial)
{
	bool single = (st->io_mode == MSPI_IO_MODE_SINGLE) &&
		      (st->data_rate == MSPI_DATA_RATE_SINGLE);

	if (qspi_dev_resting_serial(st) && qspi_xfer_fits_serial(xfer)) {
		*serial = true;
	} else if (single) {
		*serial = false;
	} else {
		LOG_ERR("No engine for transfer: CPP %d, io_mode %d, data_rate %d, cmd %u, addr %u",
			st->cpp, st->io_mode, st->data_rate, xfer->cmd_length, xfer->addr_length);
		return -ENOTSUP;
	}

	return 0;
}

/*
 * Put the controller back on the active child's resting engine.
 *
 * mspi_mchp_transceive() sets restore_resting_mode when one transfer runs on
 * the engine the child does not rest in. This writes CTRLB.MODE/CSMODE back
 * (serial memory mode for a CPP mode 0 child, SPI mode otherwise) and clears
 * the flag. It does nothing if the flag is clear.
 *
 * Called with ctx.lock held, after the transfer has ended and before the GPIO
 * CS is deasserted and ctx.lock is released.
 *
 * Takes dev (the MSPI controller device).
 */
static void qspi_restore_resting_mode(const struct device *dev)
{
	struct mspi_sam_qspi_data *data = dev->data;
	const struct mspi_sam_qspi_cfg *cfg = dev->config;

	if (data->restore_resting_mode) {
		qspi_set_engine(cfg->reg_cfg.regs,
				qspi_dev_resting_serial(&data->hw_cache[data->active_dev_idx]));
		data->restore_resting_mode = false;
	}
}

/* Save BAUD/CTRLB/INSTRFRAME for a child; called after every successful configuration. */
static inline void qspi_snapshot_hw(qspi_registers_t *q, struct mspi_mchp_cached_hw_cfg *st)
{
	st->baud_reg = q->QSPI_BAUD;
	st->ctrlb_reg = q->QSPI_CTRLB;
	st->instrframe_bits = q->QSPI_INSTRFRAME & INSTRFRAME_CACHED_MASK;
	st->is_configured = true;
}

static inline bool qspi_is_cs_deassert(qspi_registers_t *q)
{
	return ((q->QSPI_STATUS & QSPI_STATUS_CSSTATUS_Msk) != 0);
}

static inline void qspi_clear_all_interrupts(qspi_registers_t *q)
{
	q->QSPI_INTFLAG = QSPI_INTFLAG_RXC_Msk | QSPI_INTFLAG_DRE_Msk | QSPI_INTFLAG_TXC_Msk |
			  QSPI_INTFLAG_ERROR_Msk | QSPI_INTFLAG_CSRISE_Msk |
			  QSPI_INTFLAG_INSTREND_Msk;
}

static inline void qspi_disable_all_interrupts(qspi_registers_t *q)
{
	q->QSPI_INTENCLR =
		(QSPI_INTENCLR_RXC_Msk | QSPI_INTENCLR_DRE_Msk | QSPI_INTENCLR_TXC_Msk |
		 QSPI_INTENCLR_ERROR_Msk | QSPI_INTENCLR_CSRISE_Msk | QSPI_INTENCLR_INSTREND_Msk);
}

static inline void qspi_end_transfer(qspi_registers_t *q)
{
	q->QSPI_CTRLA = QSPI_CTRLA_ENABLE_Msk | QSPI_CTRLA_LASTXFER_Msk;
}

/*
 * Longest wait for INTFLAG.DRE after a failure. A held byte moves into the shifter once
 * the byte now shifting has ended (at most 8 x 256 / CLK_QSPI_AHB = 17 us, BAUD is 8 bits)
 * and CTRLB.DLYBCT has passed (at most 255 x 32 / CLK_QSPI_AHB = 68 us). 100 us covers
 * both at 120 MHz; a slower CLK_QSPI_AHB scales both up.
 */
#define QSPI_ABORT_DRE_WAIT_US	100

/*
 * Longest wait for STATUS.CSSTATUS to show CS high. Used at the end of a polled SPI mode
 * transfer (after INTFLAG.TXC) and before every new transfer, as CS can still read low
 * for a short time. In SPI mode it covers the largest CTRLB.DLYBCT delay (255 x 32 /
 * CLK_QSPI_AHB = 68 us) plus one byte at BAUD = 255 (8 x 256 / CLK_QSPI_AHB = 17 us):
 * 85 us at 120 MHz. Raise it for a slower clock.
 */
#define QSPI_CS_RISE_WAIT_US	100

/*
 * End an SPI mode frame after a failure (ISR error branches, async timeout).
 *
 * With CTRLB.WDRBT set, a byte already written to TXDATA can wait (INTFLAG.DRE = 0)
 * until RXDATA is read. CTRLA.LASTXFER written while it waits on an idle shifter
 * raises CS at once, and the byte later starts a new frame that nothing ends.
 * So read RXDATA (releases the byte), wait for INTFLAG.DRE (the byte is in the
 * shifter), then write CTRLA.LASTXFER: CS rises after that byte.
 */
static inline void qspi_spi_abort_frame(qspi_registers_t *q)
{
	(void)q->QSPI_RXDATA;
	if (!WAIT_FOR(((q->QSPI_INTFLAG & QSPI_INTFLAG_DRE_Msk) != 0U),
		      QSPI_ABORT_DRE_WAIT_US, NULL)) {
		LOG_WRN("Held TXDATA byte did not start, CS may stay low");
	}
	qspi_end_transfer(q);
}

/*
 * INTFLAG reads to try before a timed wait. Only decides when the timed wait starts; a flag
 * that is slower than this (slow SCK, preemption) is still caught by the timed wait.
 * The number is a tuning choice, not a derived number.
 */
#define QSPI_FAST_SPIN	64

/*
 * Wait for an INTFLAG bit. WAIT_FOR() reads the cycle counter twice before its first flag
 * check (about 330 cycles at 120 MHz with the cache off), longer than a byte needs on the
 * wire at BAUD = 1 (16 CLK_QSPI_AHB cycles). In the measured runs every flag was set on the
 * first INTFLAG read, so the timer reads were most of the cost per byte. Read INTFLAG up to
 * QSPI_FAST_SPIN times first and start the timed wait only if the flag has not appeared.
 *
 * Returns true if the flag is set, false if timeout_us elapsed after the fast reads.
 */
static inline bool qspi_wait_intflag(qspi_registers_t *q, uint32_t flag, uint32_t timeout_us)
{
	for (uint32_t i = 0; i < QSPI_FAST_SPIN; i++) {
		if ((q->QSPI_INTFLAG & flag) != 0U) {
			return true;
		}
	}

	return WAIT_FOR(((q->QSPI_INTFLAG & flag) != 0U), timeout_us, k_busy_wait(DELAY_US));
}

static int qspi_set_enabled(qspi_registers_t *q, bool enable)
{
	uint32_t want = 0;

	if (enable) {
		want = QSPI_STATUS_ENABLE_Msk;
		q->QSPI_CTRLA |= QSPI_CTRLA_ENABLE_Msk;
	} else {
		q->QSPI_CTRLA &= ~QSPI_CTRLA_ENABLE_Msk;
	}

	if (WAIT_FOR(((q->QSPI_STATUS & QSPI_STATUS_ENABLE_Msk) == want), TIMEOUT_VALUE_US,
		      k_busy_wait(DELAY_US)) == 0) {
		LOG_ERR("QSPI %s flag setting timed out", enable ? "enable" : "disable");
		return -ETIMEDOUT;
	}

	return 0;
}

/*
 * Load a child's saved BAUD/CTRLB/INSTRFRAME bits (other INSTRFRAME fields are per transfer).
 *
 * QSPI is disabled around the writes. INSTRFRAME is not enable-protected, and writing it
 * while enabled in serial memory mode with DATAEN = 0 sends an instruction frame
 * (DS60001507 37.6.8.2); after a command-only transfer it still holds that command's
 * INSTREN/ADDREN bits. QSPI is enabled again even if the disable timed out, so a failed
 * call never leaves the controller off. Called with ctx.lock held, or during init.
 *
 * Returns 0 on success, or -ETIMEDOUT (nothing is loaded if the disable timed out).
 */
static int qspi_restore_hw(qspi_registers_t *q, const struct mspi_mchp_cached_hw_cfg *st)
{
	int ret;

	ret = qspi_set_enabled(q, false);
	if (ret == 0) {
		q->QSPI_BAUD = st->baud_reg;
		q->QSPI_CTRLB = st->ctrlb_reg;
		q->QSPI_INSTRFRAME = (q->QSPI_INSTRFRAME & ~INSTRFRAME_CACHED_MASK) |
				     st->instrframe_bits;
	}

	if (qspi_set_enabled(q, true) != 0) {
		ret = -ETIMEDOUT;
	}

	return ret;
}

/*
 * Assert GPIO chip select for a device.
 *
 * Activates the chip select (CS) GPIO for the specified device index
 * in software multi-peripheral mode. If the device uses hardware CS
 * (ce_gpios entry is NULL), this is a no-op.
 *
 * Takes controller (pointer to MSPI controller device) and dev_idx
 * (chip select index of the target device).
 *
 * Returns 0 on success, -EINVAL if device index is out of range.
 */
static int gpio_cs_assert(const struct device *controller, uint16_t dev_idx)
{
	const struct mspi_sam_qspi_cfg *cfg = controller->config;
	const struct gpio_dt_spec *ce;

	if (cfg->sw_multi_periph == false) {
		return 0;  /* Not in multi-peripheral mode, hardware CS only */
	}

	if (dev_idx >= cfg->ce_gpios_len) {
		LOG_ERR("Invalid device index %d (max %d)", dev_idx, cfg->ce_gpios_len - 1);
		return -EINVAL;
	}

	ce = &cfg->ce_gpios[dev_idx];

	if (ce->port == NULL) {
		return 0;  /* No GPIO CS for this device, uses hardware CS */
	}

	/* Assert CS (gpio_pin_set_dt handles active-low/active-high via DT flags) */
	return gpio_pin_set_dt(ce, 1);
}

/*
 * De-assert GPIO chip select for a device.
 *
 * Deactivates the chip select (CS) GPIO for the specified device index
 * in software multi-peripheral mode. If the device uses hardware CS
 * (ce_gpios entry is NULL), this is a no-op.
 *
 * Takes controller (pointer to MSPI controller device) and dev_idx
 * (chip select index of the target device).
 *
 * Returns 0 on success, -EINVAL if device index is out of range.
 */
static int gpio_cs_deassert(const struct device *controller, uint16_t dev_idx)
{
	const struct mspi_sam_qspi_cfg *cfg = controller->config;
	const struct gpio_dt_spec *ce;

	if (cfg->sw_multi_periph == false) {
		return 0;  /* Not in multi-peripheral mode, hardware CS only */
	}

	if (dev_idx >= cfg->ce_gpios_len) {
		LOG_ERR("Invalid device index %d (max %d)", dev_idx, cfg->ce_gpios_len - 1);
		return -EINVAL;
	}

	ce = &cfg->ce_gpios[dev_idx];

	if (ce->port == NULL) {
		return 0;  /* No GPIO CS for this device, uses hardware CS */
	}

	/* De-assert CS (gpio_pin_set_dt handles active-low/active-high via DT flags) */
	return gpio_pin_set_dt(ce, 0);
}

/* Clear interrupt error flag if exists before
 * waiting for DRE,RXC,TXC.
 */
static int qspi_check_and_clear_error(qspi_registers_t *q)
{
	if ((q->QSPI_INTFLAG & QSPI_INTFLAG_ERROR_Msk) != 0) {
		/* clear error flag if set*/
		q->QSPI_INTFLAG = QSPI_INTFLAG_ERROR_Msk;

		/* flush out any stale RXDATA */
		(void)q->QSPI_RXDATA;

		LOG_ERR("QSPI transfer error detected");
		return -EIO;
	}

	return 0;
}

/*
 * Find the position of a child in the devicetree-ordered child tables.
 *
 * child_desc[] and child_cfg[] are generated at build time with one entry per
 * enabled child, in devicetree order. dev_idx comes from the caller's
 * struct mspi_dev_id (normally MSPI_DEVICE_ID_DT(), i.e. the child's reg value)
 * and can differ from the child's position, so a child must always be looked
 * up by its chip select, never indexed by dev_idx.
 *
 * Takes cfg (controller configuration), dev_idx (chip select of the child) and
 * pos (output: position of the child in the tables).
 *
 * Returns 0 on success, or -ENODEV if no child uses this chip select.
 */
static int mspi_find_child_pos(const struct mspi_sam_qspi_cfg *cfg, uint16_t dev_idx,
			       uint16_t *pos)
{
	for (uint16_t i = 0; i < cfg->num_children; i++) {
		if (cfg->child_desc[i].cs == dev_idx) {
			*pos = i;
			return 0;
		}
	}
	LOG_ERR("No child node found for dev_idx %d", dev_idx);

	return -ENODEV;
}

/*
 * Clear every child's saved state and seed its settings from devicetree.
 *
 * hw_cache is indexed by dev_idx (the child's reg value), so every enabled
 * child's reg must be unique and below num_children. Each entry is zeroed
 * (is_configured = false: no BAUD/CTRLB/INSTRFRAME copy exists, so
 * qspi_bus_switch() loads nothing) and cpp/io_mode/data_rate are seeded from
 * the child's devicetree config. Also clears the pending engine restore and,
 * with CONFIG_MSPI_SCRAMBLE, the saved scramble setting: the preceding
 * CTRLA.SWRST returned QSPI_SCRAMBCTRL/QSPI_SCRAMBKEY to their reset values
 * (scrambling off), so the application has to call scramble_config() again.
 * Called at init and on re_init, before mspi_apply_child_configs().
 *
 * Takes controller (MSPI controller device).
 *
 * Returns 0 on success, or -EINVAL if a child's reg is out of range or used
 * by two children.
 */
static int qspi_reset_dev_state(const struct device *controller)
{
	const struct mspi_sam_qspi_cfg *cfg = controller->config;
	struct mspi_sam_qspi_data *data = controller->data;

#if defined(CONFIG_MSPI_SCRAMBLE)
	memset(&data->scramble_cfg, 0, sizeof(data->scramble_cfg));
#endif

	for (uint16_t pos = 0U; pos < cfg->num_children; pos++) {
		const struct mspi_child_cfg *child = &cfg->child_cfg[pos];
		uint16_t dev_idx = child->id.dev_idx;
		struct mspi_mchp_cached_hw_cfg *st;
		uint16_t first;

		if (dev_idx >= cfg->num_children) {
			LOG_ERR("Child %u: reg %u must be below the child count %u", pos,
				dev_idx, cfg->num_children);
			return -EINVAL;
		}

		(void)mspi_find_child_pos(cfg, dev_idx, &first);
		if (first != pos) {
			LOG_ERR("Children %u and %u share reg %u", first, pos, dev_idx);
			return -EINVAL;
		}

		st = &data->hw_cache[dev_idx];
		memset(st, 0, sizeof(*st));
		st->cpp = child->cfg.cpp;
		st->io_mode = child->cfg.io_mode;
		st->data_rate = child->cfg.data_rate;
	}

	data->restore_resting_mode = false;
	data->active_regs_valid = true;	/* no reload of the active child at init */

	return 0;
}

/*
 * Validate the chip-select (CE) index against controller limits.
 *
 * When enabled through the mask, checks that the device chip-select index
 * does not exceed the number of chip-select GPIOs supported by the MSPI
 * controller. This also handles the case where no external CE GPIOs are
 * defined.
 *
 * Takes mask (bitmask indicating whether CE index validation should be
 * performed via MSPI_DEVICE_CONFIG_CE_NUM), dev_id (pointer to device
 * identifier containing the chip-select index), and ccfg (pointer to
 * controller configuration providing the number of supported CE GPIOs).
 *
 * Returns 0 on success, or -EINVAL if the chip-select index is invalid.
 */
static int mspi_check_cs_index_limit(uint32_t mask, const struct mspi_dev_id *dev_id,
				const struct mspi_sam_qspi_cfg *ccfg)
{
	if ((mask & MSPI_DEVICE_CONFIG_CE_NUM) != 0) {
		/* greater than max CE lines */
		if (dev_id->dev_idx > ccfg->mspicfg.num_ce_gpios) {
			LOG_ERR("Invalid CE number");
			return -EINVAL;
		}
	}

	return 0;
}

/* Helper function to calculate the baud rate divisor */
static int qspi_calc_baud(uint32_t clk_freq, uint32_t target_freq,
			   uint8_t *baud_out)
{
	uint32_t baud_calc;

	if (target_freq == 0) {
		LOG_ERR("Invalid frequency");
		return -EINVAL;
	}

	/* SCK = clk_freq / (BAUD + 1). Round the divider up so SCK never exceeds the target. */
	baud_calc = DIV_ROUND_UP(clk_freq, target_freq) - 1;

	if (baud_calc > QSPI_BAUD_MAX) {
		LOG_ERR("Requested frequency %u Hz too low (min ~%u Hz)",
			target_freq, clk_freq / (QSPI_BAUD_MAX + 1));
		return -EINVAL;
	}

	LOG_DBG("Requested %u Hz, SCK %u Hz", target_freq, clk_freq / (baud_calc + 1));

	*baud_out = (uint8_t)baud_calc;
	return 0;
}

/*
 * Configure the MSPI baud rate (serial clock frequency).
 *
 * Does nothing when MSPI_DEVICE_CONFIG_FREQUENCY is not set in the mask.
 * Otherwise retrieves the QSPI AHB clock frequency (polling only while the
 * clock driver still reports 0), validates the requested device frequency,
 * computes the corresponding baud divider, and programs the QSPI BAUD
 * register.
 *
 * Takes mask (bitmask indicating whether frequency configuration should be
 * applied via MSPI_DEVICE_CONFIG_FREQUENCY), cfg (pointer to device
 * configuration containing the target MSPI clock frequency), ccfg (pointer
 * to controller configuration providing clock and maximum frequency info),
 * and q (pointer to the QSPI hardware register block).
 *
 * Returns 0 on success, -EINVAL for invalid frequency, -ETIMEDOUT if clock
 * rate retrieval times out, or a propagated error from the clock control driver.
 */
static int mspi_set_baud(uint32_t mask, const struct mspi_dev_cfg *cfg,
			 const struct mspi_sam_qspi_cfg *ccfg, qspi_registers_t *q)
{
	int ret;
	uint8_t baud = 0;
	uint32_t ahb_clk_freq = 0;
	uint32_t tries = CLOCK_FREQ_RETRY_COUNT;

	if ((mask & MSPI_DEVICE_CONFIG_FREQUENCY) == 0U) {
		return 0;
	}

	/* wait for QSPI_AHB to get its frequency from clock driver */
	while (true) {
		ret = clock_control_get_rate(DEVICE_DT_GET(CLOCK_NODE), ccfg->mspi_clock.mclk_ahb,
					     &ahb_clk_freq);
		if (ret != 0) {
			return ret;
		}
		if (ahb_clk_freq != 0) {
			break;
		}
		if (--tries == 0) {
			LOG_ERR("Timed out getting frequency of clock AHB");
			return -ETIMEDOUT;
		}
		k_sleep(K_MSEC(CLOCK_FREQ_POLL_INTERVAL_MS));
	}

	if (cfg->freq == 0 || cfg->freq > ccfg->mspicfg.max_freq) {
		LOG_ERR("Invalid frequency");
		return -EINVAL;
	}

	ret = qspi_calc_baud(ahb_clk_freq, cfg->freq, &baud);
	if (ret != 0) {
		LOG_ERR("Baud rate divisor error");
		return ret;
	}
	qspi_set_baud(q, baud);

	return 0;
}

/*
 * Translate an MSPI I/O mode into the INSTRFRAME.WIDTH encoding.
 *
 * Pure lookup with no register access, so it is shared by the check pass
 * (qspi_validate_dev_cfg) and the write pass (mspi_set_width).
 *
 * Takes io_mode (requested MSPI I/O mode) and width (output: WIDTH value).
 *
 * Returns 0 on success, or -EINVAL if the I/O mode is wider than quad.
 */
static int qspi_io_mode_to_width(enum mspi_io_mode io_mode, uint8_t *width)
{
	switch (io_mode) {
	case MSPI_IO_MODE_SINGLE:
		*width = 0;
		break;

	case MSPI_IO_MODE_DUAL_1_1_2:
		*width = 1;
		break;

	case MSPI_IO_MODE_QUAD_1_1_4:
		*width = 2;
		break;

	case MSPI_IO_MODE_DUAL_1_2_2:
		*width = 3;
		break;

	case MSPI_IO_MODE_QUAD_1_4_4:
		*width = 4;
		break;

	case MSPI_IO_MODE_DUAL:
		*width = 5;
		break;

	case MSPI_IO_MODE_QUAD:
		*width = 6;
		break;

	case MSPI_IO_MODE_OCTAL:
	case MSPI_IO_MODE_OCTAL_1_1_8:
	case MSPI_IO_MODE_OCTAL_1_8_8:
	case MSPI_IO_MODE_HEX:
	case MSPI_IO_MODE_HEX_8_8_16:
	case MSPI_IO_MODE_HEX_8_16_16:
	default:
		LOG_ERR("MCU does not support above quad IO mode");
		return -EINVAL;
	}

	return 0;
}

/*
 * Configure the MSPI data bus width (I/O mode).
 *
 * When enabled through the mask, programs the WIDTH field in the QSPI
 * INSTRFRAME register for the requested I/O mode.
 *
 * Takes mask (bitmask indicating whether I/O mode configuration should be
 * applied via MSPI_DEVICE_CONFIG_IO_MODE), cfg (pointer to device
 * configuration containing the MSPI I/O mode), and q (pointer to the QSPI
 * hardware register block).
 *
 * Returns 0 on success, or -EINVAL if the requested I/O mode is unsupported.
 */
static int mspi_set_width(uint32_t mask, const struct mspi_dev_cfg *cfg, qspi_registers_t *q)
{
	uint8_t width;
	int ret;

	if ((mask & MSPI_DEVICE_CONFIG_IO_MODE) == 0) {
		return 0;
	}

	ret = qspi_io_mode_to_width(cfg->io_mode, &width);
	if (ret != 0) {
		return ret;
	}

	/* set WIDTH bitfields in INSTRFRAME register */
	q->QSPI_INSTRFRAME = (q->QSPI_INSTRFRAME & ~QSPI_INSTRFRAME_WIDTH_Msk) |
			     QSPI_INSTRFRAME_WIDTH(width);

	return 0;
}

/*
 * Configure QSPI clock polarity and phase (CPOL/CPHA).
 *
 * Applies the CPP (Clock Polarity/Phase) mode from the device
 * configuration to the QSPI_BAUD register when the corresponding
 * mask bit (MSPI_DEVICE_CONFIG_CPP) is set.
 *
 * Takes mask (bitmask indicating which MSPI configuration fields should be
 * applied), cfg (pointer to device configuration containing the CPP mode),
 * and q (pointer to QSPI register block).
 *
 * Returns 0 on success, or -EINVAL if an invalid CPP mode is provided.
 */
static int set_clock_pol_pha(uint32_t mask, const struct mspi_dev_cfg *cfg, qspi_registers_t *q)
{
	if ((mask & MSPI_DEVICE_CONFIG_CPP) != 0) {
		switch (cfg->cpp) {
		case MSPI_CPP_MODE_0:
			q->QSPI_BAUD =
				(q->QSPI_BAUD & ~(QSPI_BAUD_CPOL_Msk | QSPI_BAUD_CPHA_Msk)) |
				(QSPI_BAUD_CPOL(0) | QSPI_BAUD_CPHA(0));
			break;

		case MSPI_CPP_MODE_1:
			q->QSPI_BAUD =
				(q->QSPI_BAUD & ~(QSPI_BAUD_CPOL_Msk | QSPI_BAUD_CPHA_Msk)) |
				(QSPI_BAUD_CPOL(0) | QSPI_BAUD_CPHA(1));
			break;

		case MSPI_CPP_MODE_2:
			q->QSPI_BAUD =
				(q->QSPI_BAUD & ~(QSPI_BAUD_CPOL_Msk | QSPI_BAUD_CPHA_Msk)) |
				(QSPI_BAUD_CPOL(1) | QSPI_BAUD_CPHA(0));
			break;

		case MSPI_CPP_MODE_3:
			q->QSPI_BAUD =
				(q->QSPI_BAUD & ~(QSPI_BAUD_CPOL_Msk | QSPI_BAUD_CPHA_Msk)) |
				(QSPI_BAUD_CPOL(1) | QSPI_BAUD_CPHA(1));
			break;

		default:
			LOG_ERR("Invalid CPP mode");
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * Validate and report the chip-select (CE) polarity configuration.
 *
 * Checks whether CE polarity should be applied based on the mask and
 * verifies that the provided polarity value is valid (0 = active low,
 * 1 = active high).
 *
 * Takes mask (bitmask indicating which MSPI configuration fields are active,
 * e.g., MSPI_DEVICE_CONFIG_CE_POL) and cfg (pointer to device configuration
 * containing the CE polarity value).
 *
 * Returns 0 on success, or -EINVAL if the CE polarity is invalid.
 */
static int mspi_check_cs_polarity(uint32_t mask, const struct mspi_dev_cfg *cfg)
{
	if ((mask & MSPI_DEVICE_CONFIG_CE_POL) != 0) {
		if (cfg->ce_polarity > MSPI_CE_ACTIVE_HIGH) {
			LOG_ERR("Invalid CE polarity");
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * Check whether DQS mode is requested and report unsupported usage.
 *
 * Returns an error if DQS (Data Strobe) mode is enabled, as this MCU does
 * not support it. The DQS bit in the mask only selects the field to apply,
 * so a request to leave DQS disabled is valid.
 *
 * Takes mask (bitmask indicating which MSPI configuration options are being
 * applied, e.g., MSPI_DEVICE_CONFIG_DQS) and cfg (device configuration
 * holding the dqs_enable value).
 *
 * Returns 0 if DQS is not requested, or -EINVAL if DQS mode is unsupported.
 */
static int mspi_check_dqs_support(uint32_t mask, const struct mspi_dev_cfg *cfg)
{
	if (((mask & MSPI_DEVICE_CONFIG_DQS) != 0) && cfg->dqs_enable) {
		LOG_ERR("DQS mode not supported by MCU");
		return -EINVAL;
	}

	return 0;
}

/*
 * Program the default TX/RX dummy cycles (INSTRFRAME.DUMMYLEN).
 *
 * DUMMYLEN is a 5-bit field shared by TX and RX; when both are given, RX is
 * written last. A value above 31 is accepted but not written: the serial memory
 * engine cannot use it, so such transfers go to the SPI engine instead (see
 * the engine rule). Every serial transfer also sets DUMMYLEN itself.
 *
 * Takes mask (MSPI_DEVICE_CONFIG_TX_DUMMY and/or MSPI_DEVICE_CONFIG_RX_DUMMY),
 * cfg (device configuration with the dummy values), and q (QSPI registers).
 */
static void mspi_set_dummy(uint32_t mask, const struct mspi_dev_cfg *cfg, qspi_registers_t *q)
{
	if (((mask & MSPI_DEVICE_CONFIG_TX_DUMMY) != 0) && (cfg->tx_dummy <= QSPI_DUMMY_MAX)) {
		qspi_set_dummy_bits(q, cfg->tx_dummy);
	}

	if (((mask & MSPI_DEVICE_CONFIG_RX_DUMMY) != 0) && (cfg->rx_dummy <= QSPI_DUMMY_MAX)) {
		qspi_set_dummy_bits(q, cfg->rx_dummy);
	}
}

/*
 * Validate read and write command opcodes.
 *
 * Ensures that the configured read and write commands are valid 1-byte
 * or 2 bytes opcodes when the corresponding mask bits are set. Logs the selected
 * commands after successful validation.
 *
 * Takes mask (bitmask indicating which opcode fields should be validated
 * via MSPI_DEVICE_CONFIG_READ_CMD and/or MSPI_DEVICE_CONFIG_WRITE_CMD)
 * and cfg (pointer to device configuration containing the read and write
 * command values).
 *
 * Returns 0 on success, or -EINVAL if any opcode exceeds the 1 or 2 byte range.
 */
static int mspi_check_read_write_cmd(uint32_t mask, const struct mspi_dev_cfg *cfg)
{
	uint32_t max_cmd = 0U;

	switch (cfg->cmd_length) {
	case 0:
		max_cmd = 0U;
		break;
	case 1:
		max_cmd = QSPI_CMD_1BYTE_MAX;
		break;
	case 2:
		max_cmd = QSPI_CMD_2BYTE_MAX;
		break;
	default:
		/* Greater than 2 is checked by mspi_check_cmd_length() function */
		LOG_ERR("Invalid read/write command");
		return -EINVAL;
	}

	/* Read Command input sanity check */
	if ((mask & MSPI_DEVICE_CONFIG_READ_CMD) != 0) {
		if (cfg->read_cmd > max_cmd) {
			LOG_ERR("Invalid read command");
			return -EINVAL;
		}
	}

	/* Write Command input sanity check */
	if ((mask & MSPI_DEVICE_CONFIG_WRITE_CMD) != 0) {
		if (cfg->write_cmd > max_cmd) {
			LOG_ERR("Invalid write command");
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * Validate the SPI command length.
 *
 * Checks whether the command length configuration is enabled in the mask
 * and verifies that the provided length does not exceed 2 bytes.
 *
 * Takes mask (bitmask indicating whether command-length configuration
 * should be applied via MSPI_DEVICE_CONFIG_CMD_LEN) and cfg (pointer to
 * device configuration containing the command length).
 *
 * Returns 0 on success, or -EINVAL if the command length is greater than
 * 2 bytes.
 */
static int mspi_check_cmd_length(uint32_t mask, const struct mspi_dev_cfg *cfg)
{
	if ((mask & MSPI_DEVICE_CONFIG_CMD_LEN) != 0) {
		/* max 2 bytes */
		if (cfg->cmd_length > 2) {
			LOG_ERR("Invalid command length");
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * Program the default address length (INSTRFRAME.ADDRLEN).
 *
 * The hardware field has only 24-bit and 32-bit, so it is written only for
 * 3 or 4 bytes. 0-2 byte addresses are accepted by dev_config but only the SPI
 * engine can send them (in software), so nothing is written for them. Every
 * serial transfer also sets ADDRLEN itself.
 *
 * Takes mask (MSPI_DEVICE_CONFIG_ADDR_LEN), cfg (device configuration with the
 * address length in bytes), and q (QSPI registers).
 */
static void mspi_set_addr_length(uint32_t mask, const struct mspi_dev_cfg *cfg,
				 qspi_registers_t *q)
{
	uint32_t addrlen;

	if ((mask & MSPI_DEVICE_CONFIG_ADDR_LEN) == 0) {
		return;
	}

	if (cfg->addr_length == MCHP_HAL_MSPI_ADDR_3_BYTE) {
		addrlen = QSPI_INSTRFRAME_ADDRLEN_24BITS;
	} else if (cfg->addr_length == MCHP_HAL_MSPI_ADDR_4_BYTE) {
		addrlen = QSPI_INSTRFRAME_ADDRLEN_32BITS;
	} else {
		return;
	}

	q->QSPI_INSTRFRAME = (q->QSPI_INSTRFRAME & ~QSPI_INSTRFRAME_ADDRLEN_Msk) | addrlen;
}

/*
 * Validate the configured memory boundary.
 *
 * When enabled through the mask, verifies that the memory boundary falls
 * within the supported valid range (0 to 16 MB). Logs the configured
 * boundary on success.
 *
 * Takes mask (bitmask indicating whether memory-boundary configuration
 * should be applied via MSPI_DEVICE_CONFIG_MEM_BOUND) and cfg (pointer
 * to device configuration containing the memory boundary value in bytes).
 *
 * Returns 0 on success, or -EINVAL if the boundary is outside the valid range.
 */
static int mspi_check_mem_bound(uint32_t mask, const struct mspi_dev_cfg *cfg)
{
	if ((mask & MSPI_DEVICE_CONFIG_MEM_BOUND) != 0) {
		/* max 16MB */
		if (cfg->mem_boundary > QSPI_MEM_BOUNDARY_MAX) {
			LOG_ERR("Invalid memory boundary");
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * Release the MSPI context after transfer completion.
 *
 * Clears transfer state and releases the semaphore to allow the next transfer.
 */
static inline void mspi_context_release(struct mspi_context *ctx)
{
	ctx->owner = NULL;
	ctx->xfer.num_packet = 0;
	k_sem_give(&ctx->lock);
}

/*
 * Invoke user callback with properly populated context.
 * Runs on the system work queue (from the async work handlers) with ctx.lock
 * held, so the user callback must follow the rules in
 * mspi_mchp_register_callback(). The held ctx.lock also means the cbs/cb_ctxs
 * pair read here cannot change during the transfer.
 *
 * Takes dev (Device pointer), evt_type (Event type: MSPI_BUS_XFER_COMPLETE,
 * MSPI_BUS_ERROR, MSPI_BUS_TIMEOUT), packet_idx (Index of the packet that
 * triggered this callback), and status (Status code: 0 for success, negative
 * errno for error).
 */
static void mspi_invoke_user_callback(const struct device *dev,
				 enum mspi_bus_event evt_type,
				 uint32_t packet_idx,
				 int status)
{
	struct mspi_sam_qspi_data *data = dev->data;
	struct mspi_context *ctx = &data->ctx;
	const struct mspi_xfer_packet *packet;
	struct mspi_callback_context *cb_ctx;

	/* Validate packet index */
	if (packet_idx >= ctx->xfer.num_packet) {
		LOG_ERR("Invalid packet index %u (max %u)", packet_idx,
			ctx->xfer.num_packet);
		return;
	}

	packet = &ctx->xfer.packets[packet_idx];
	cb_ctx = data->cb_ctxs[data->active_dev_idx][evt_type];

	/* Check if callback is registered for this device and event */
	if (data->cbs[data->active_dev_idx][evt_type] == NULL || cb_ctx == NULL) {
		return;
	}

	/* Check if this packet requests callback for this event type */
	if (!(packet->cb_mask & BIT(evt_type))) {
		return;
	}

	/* Populate callback context */
	cb_ctx->mspi_evt.evt_type = evt_type;
	cb_ctx->mspi_evt.evt_data.controller = dev;
	cb_ctx->mspi_evt.evt_data.dev_id = data->dev_id;
	cb_ctx->mspi_evt.evt_data.packet = packet;
	cb_ctx->mspi_evt.evt_data.packet_idx = packet_idx;
	cb_ctx->mspi_evt.evt_data.status = status;

	/* Invoke the callback(2nd argument tells if non-zero address
	 * length exists or not for the transfer)
	 */
	data->cbs[data->active_dev_idx][evt_type](cb_ctx, (int)(ctx->xfer.addr_length > 0));
}

static void mspi_cleanup(struct mspi_sam_qspi_data *data, int async_result)
{
	const struct device *dev = data->dev;
	struct mspi_context *ctx = &data->ctx;
	uint32_t packet_idx = ctx->packets_done;

	/* All packets done or error occurred */
	if (async_result < 0) {
		mspi_invoke_user_callback(dev, MSPI_BUS_ERROR, packet_idx, async_result);
	}

	/* Note: Final MSPI_BUS_XFER_COMPLETE callback was already invoked above
	 * for the last packet if its cb_mask was set.
	 */

	qspi_restore_resting_mode(dev);

	/* De-assert GPIO CS */
	gpio_cs_deassert(dev, data->active_dev_idx);

	/* Release context lock */
	mspi_context_release(ctx);
}

/*
 * Timer handler for async transfer timeout.
 * Called in timer/ISR context - must be fast, just submits work.
 */
static void mspi_async_timeout_timer_handler(struct k_timer *timer)
{
	struct mspi_sam_qspi_data *data =
		CONTAINER_OF(timer, struct mspi_sam_qspi_data, async_timer);
	int ret;

	/* Defer timeout handling to thread context */
	ret = k_work_submit(&data->async_timeout_work);
	if (ret < 0) {
		LOG_ERR("Async timeout timer handler error: %d", ret);
	}
}

/*
 * Work handler for timeout - runs in thread context.
 * Cleans up transfer, invokes MSPI_BUS_TIMEOUT callback.
 */
static void mspi_async_timeout_work_handler(struct k_work *work)
{
	struct mspi_sam_qspi_data *data =
		CONTAINER_OF(work, struct mspi_sam_qspi_data, async_timeout_work);
	const struct device *dev = data->dev;
	const struct mspi_sam_qspi_cfg *cfg = dev->config;
	struct mspi_context *ctx = &data->ctx;
	qspi_registers_t *q = cfg->reg_cfg.regs;

	/* Check if ISR already fired (packet actually completed) - stale timeout */
	if (data->async_packet_complete) {
		return;
	}

	/* Mark that timeout handler is taking over */
	data->async_timed_out = true;

	/* Stop hardware - disable all interrupts. Done before the log below: LOG_ERR can take
	 * milliseconds (immediate mode over a UART), and the packet could still complete meanwhile.
	 */
	qspi_disable_all_interrupts(q);

	LOG_ERR("Async transfer timed out at packet %d", ctx->packets_done);

	/* End the transfer (deassert CS). TXDATA/RXDATA exist only in SPI mode (CTRLB.MODE = 0) */
	if ((q->QSPI_CTRLB & QSPI_CTRLB_MODE_Msk) == 0U) {
		qspi_spi_abort_frame(q);
	} else {
		qspi_end_transfer(q);
	}

	qspi_restore_resting_mode(dev);

	/* deassert CS */
	gpio_cs_deassert(dev, data->active_dev_idx);

	/* Reset transfer state */
	data->qspi_obj.transfer_is_busy = false;
	data->is_last_byte_xfer_in_progress = false;

	/* Invoke timeout callback */
	mspi_invoke_user_callback(dev, MSPI_BUS_TIMEOUT, ctx->packets_done, -ETIMEDOUT);

	/* The ISR can fire between the async_packet_complete check and
	 * qspi_disable_all_interrupts() above, and queue the packet work:
	 *   serial: INSTREND (packet done), ERROR;
	 *   SPI:    TXC (packet done), ERROR, or an RXC/DRE handler failure (-EINVAL, -EOVERFLOW).
	 * Drop it, so it cannot run against the next transfer. A packet that completes this
	 * close to its deadline is reported as MSPI_BUS_TIMEOUT: the timeout won the race.
	 */
	(void)k_work_cancel(&data->async_packet_work);

	/* Release context lock */
	mspi_context_release(ctx);
}

/*
 * Work handler for packet completion - runs in thread context.
 * Called when ISR signals packet done via k_work_submit.
 *
 * Flow:
 * 1. Stop timeout timer
 * 2. Check for error from ISR
 * 3. Invoke per-packet callback if cb_mask set
 * 4. Increment packets_done
 * 5. If more packets: start next one
 * 6. If all done or error: invoke final callback, release context
 */
static void mspi_async_packet_work_handler(struct k_work *work)
{
	struct mspi_sam_qspi_data *data =
		CONTAINER_OF(work, struct mspi_sam_qspi_data, async_packet_work);
	const struct device *dev = data->dev;
	struct mspi_context *ctx = &data->ctx;
	uint32_t packet_idx = ctx->packets_done;
	int rc = 0;

	/* Check if timeout handler already ran and released context */
	if (data->async_timed_out) {
		return;
	}

	/* Stop timeout timer for this packet */
	k_timer_stop(&data->async_timer);

	/* The timer can expire after the ISR's k_work_cancel() and before the stop above. Its
	 * timeout work is then queued behind this handler and, once the next packet has cleared
	 * async_packet_complete, would abort that packet. Drop it.
	 */
	(void)k_work_cancel(&data->async_timeout_work);

	/* Check for error from ISR */
	rc = data->async_result;
	if (rc < 0) {
		LOG_ERR("Packet %u failed with error %d", packet_idx, rc);
		mspi_cleanup(data, rc);
		return;
	}

	/* Per-packet callback if requested (cb_mask check is inside mspi_invoke_user_callback) */
	mspi_invoke_user_callback(dev, MSPI_BUS_XFER_COMPLETE, packet_idx, 0);

	/* Move to next packet */
	ctx->packets_done++;

	/* More packets to process? */
	if (ctx->packets_done < ctx->xfer.num_packet) {
		/* Reset completion flag for next packet */
		data->async_packet_complete = false;

		/* Start next packet (mspi_start_next_packet() arms the timer once it starts) */
		rc = mspi_start_next_packet(dev);
		if (rc == 0) {
			return;  /* Continue async chain - ISR will call us again */
		}

		/* Failed to start next packet (mspi_start_next_packet() logged it) */
	}

	mspi_cleanup(data, rc);
}

/*
 * Work handler that starts packet 0 of an async transfer (queued by mspi_async_begin()).
 *
 * It runs on the system work queue, the same thread as the packet and timeout work,
 * so the timeout work cannot run while packet 0 is being started. A packet that fails
 * to start ends the transfer like a chained packet that fails: MSPI_BUS_ERROR callback,
 * then mspi_cleanup() restores CTRLB.MODE, deasserts CS and gives ctx.lock.
 */
static void mspi_async_start_work_handler(struct k_work *work)
{
	struct mspi_sam_qspi_data *data =
		CONTAINER_OF(work, struct mspi_sam_qspi_data, async_start_work);
	int rc;

	rc = mspi_start_next_packet(data->dev);
	if (rc != 0) {
		mspi_cleanup(data, rc);
	}
}

/*
 * Begin an async transfer: reset the async state and queue packet 0 on the system
 * work queue (mspi_async_start_work_handler()).
 *
 * Packet 0 is not started in the caller. A serial memory mode start copies the whole
 * packet over the AHB window, and the timeout work runs on the system work queue,
 * which outranks a normal caller thread. If the timer expired during that copy, the
 * timeout work would preempt the caller, end the frame (CTRLA.LASTXFER), deassert CS
 * and give ctx.lock while the caller was still copying. Started from the work queue,
 * packet 0 behaves like packets 1..N, and an async transceive returns without waiting
 * for any copy.
 *
 * Takes data (driver data; ctx already populated, ctx.lock held by the caller).
 *
 * Returns 0 once packet 0 is queued. From then on the work queue owns the transfer
 * and may already have finished it and given ctx.lock, so the caller must not touch
 * the registers or the async state again. Returns the negative k_work_submit() error
 * if the work queue refuses the work: nothing was started and the caller still holds
 * ctx.lock.
 */
static int mspi_async_begin(struct mspi_sam_qspi_data *data)
{
	int ret;

	data->async_result = 0;
	data->async_packet_complete = false;
	data->async_timed_out = false;

	ret = k_work_submit(&data->async_start_work);
	if (ret < 0) {
		LOG_ERR("Failed to queue async start: %d", ret);
		return ret;
	}

	return 0;
}

/*
 * Handle serial memory mode ISR (INSTREND interrupt).
 * NOTE: ISR only fires for async transfers (sync uses polling).
 */
static void mspi_isr_handle_serial_mode(const struct device *dev, uint32_t flags)
{
	const struct mspi_sam_qspi_cfg *cfg = dev->config;
	struct mspi_sam_qspi_data *data = dev->data;
	qspi_registers_t *q = cfg->reg_cfg.regs;

	int ret;

	/* Handle error flags */
	if ((flags & QSPI_INTFLAG_ERROR_Msk) != 0) {
		q->QSPI_INTFLAG = QSPI_INTFLAG_ERROR_Msk;

		/* Disable all interrupts - transfer will be aborted */
		qspi_disable_all_interrupts(q);
		data->async_result = -EIO;

		/* The packet failed. Mark it complete and cancel a queued timeout work.
		 * Otherwise that work runs first and reports MSPI_BUS_TIMEOUT instead
		 * of this error.
		 */
		data->async_packet_complete = true;
		(void)k_work_cancel(&data->async_timeout_work);

		ret = k_work_submit(&data->async_packet_work);
		if (ret < 0) {
			LOG_ERR("Failed to submit async work(Serial mode ERROR ISR): %d", ret);
		}
		return;  /* Don't process other flags after error */
	}

	if ((flags & QSPI_INTFLAG_INSTREND_Msk) != 0) {
		q->QSPI_INTFLAG = QSPI_INTFLAG_INSTREND_Msk;
		q->QSPI_INTENCLR |= QSPI_INTENCLR_INSTREND(1);

		/* Mark packet complete and cancel any pending timeout work */
		data->async_packet_complete = true;
		(void)k_work_cancel(&data->async_timeout_work);

		/* Async transfer complete - defer to workqueue thread */
		data->async_result = 0;
		ret = k_work_submit(&data->async_packet_work);
		if (ret < 0) {
			LOG_ERR("Failed to submit async work(Serial Mode): %d", ret);
		}
	}
}

/*
 * Queue the next TX byte based on transfer state.
 * Handles: address bytes -> pre-dummy -> dummy -> data.
 * Returns true if a byte was queued to TXDATA.
 */
static inline bool mspi_isr_queue_next_tx_byte(qspi_registers_t *q,
					  struct mchp_hal_spi_pio_transfer *obj,
					  const struct mspi_xfer_packet *packet)
{
	if (obj->cmd_bytes_remaining > 0) {
		q->QSPI_TXDATA = (uint8_t)(packet->cmd);
		obj->cmd_bytes_remaining--;
		obj->blocks++;
		return true;
	}

	if (obj->addrlen > 0) {
		q->QSPI_TXDATA = (uint8_t)((packet->address >>
					    (8 * (obj->addrlen - 1))) & 0xFF);
		obj->addrlen--;
		obj->blocks++;
		return true;
	}
	if (obj->dummy_bytes > 0) {
		q->QSPI_TXDATA = QSPI_DUMMY_CYCLE_BYTE;
		obj->dummy_bytes--;
		obj->blocks++;
		return true;
	}
	if (obj->rx_buffer_bytes > 0) {
		q->QSPI_TXDATA = QSPI_RX_CLOCK_BYTE;
		obj->rx_buffer_bytes--;
		obj->blocks++;
		return true;
	}
	if ((obj->tx_count < packet->num_bytes) && (packet->dir == MSPI_TX)) {
		q->QSPI_TXDATA = packet->data_buf[obj->tx_count];
		obj->tx_count++;
		obj->blocks++;
		return true;
	}
	return false;
}

/*
 * Handle RXC (Receive Complete) interrupt.
 * Returns 0 on success, negative error code on failure.
 */
static inline int mspi_isr_spi_handle_rxc(qspi_registers_t *q,
				     struct mchp_hal_spi_pio_transfer *obj,
				     const struct mspi_xfer_packet *packet)
{
	/* RXC flag clears when data read from RXDATA */
	uint32_t rx_data = (q->QSPI_RXDATA & QSPI_RXDATA_DATA_Msk) >> QSPI_RXDATA_DATA_Pos;

	if (obj->rx_drop != 0) {
		obj->rx_drop--;
	} else if ((packet->dir == MSPI_RX) && (obj->rx_count < packet->num_bytes)) {
		if (packet->data_buf == NULL) {
			return -EINVAL;
		}
		packet->data_buf[obj->rx_count] = rx_data;
		obj->rx_count++;
	} else if ((packet->dir == MSPI_RX) && (obj->rx_count >= packet->num_bytes)) {
		/* RX buffer overflow - should not happen if transfer configured correctly */
		return -EOVERFLOW;
	}

	return 0;
}

/*
 * Handle DRE (Data Register Empty) interrupt - transmit next byte.
 * Returns 0 on success, negative error code on failure.
 */
static inline int mspi_isr_spi_handle_dre(qspi_registers_t *q,
				     struct mspi_sam_qspi_data *data,
				     const struct mspi_xfer *xfer,
				     const struct mspi_xfer_packet *packet)
{
	struct mchp_hal_spi_pio_transfer *obj = &data->qspi_obj;

	size_t total_bytes = xfer->cmd_length + xfer->addr_length +
			     obj->dummy_bytes_fix + packet->num_bytes;

	q->QSPI_INTENCLR = QSPI_INTENCLR_DRE_Msk;

	/* Check for NULL data_buf before accessing it */
	if ((packet->dir == MSPI_TX) && (obj->tx_count < packet->num_bytes)) {
		if (packet->data_buf == NULL) {
			return -EINVAL;
		}
	}

	mspi_isr_queue_next_tx_byte(q, obj, packet);

	/* Check if more bytes to send */
	if (obj->blocks != total_bytes) {
		q->QSPI_INTENSET = QSPI_INTENSET_RXC_Msk | QSPI_INTENSET_DRE_Msk;
	}

	/* Check if last byte queued */
	if ((obj->blocks == total_bytes) &&
	    (data->is_last_byte_xfer_in_progress != true)) {
		data->is_last_byte_xfer_in_progress = true;
	} else if (((obj->rx_count == packet->num_bytes) && (packet->dir == MSPI_RX)) ||
		   ((obj->rx_drop == 0) && (packet->dir == MSPI_TX))) {
		q->QSPI_INTENCLR = QSPI_INTENCLR_RXC_Msk;
		q->QSPI_INTENSET = QSPI_INTENSET_DRE_Msk;
	}

	return 0;
}

/*
 * Handle TXC (Transmit Complete) interrupt - end transfer.
 * NOTE: ISR only fires for async transfers (sync uses polling).
 */
static inline void mspi_isr_spi_handle_txc(qspi_registers_t *q,
				      struct mspi_sam_qspi_data *data,
				      struct mspi_context *ctx,
				      const struct mspi_xfer *xfer,
				      const struct mspi_xfer_packet *packet)
{

	int ret;
	struct mchp_hal_spi_pio_transfer *obj = &data->qspi_obj;
	size_t total_bytes = xfer->cmd_length + xfer->addr_length +
			     obj->dummy_bytes_fix + packet->num_bytes;

	if (((obj->rx_count == packet->num_bytes) && (packet->dir == MSPI_RX)) ||
	    ((obj->blocks == total_bytes) && (packet->dir == MSPI_TX))) {
		obj->transfer_is_busy = false;
		qspi_end_transfer(q);
		/* Clear every enable the SPI start set in INTENSET (RXC/DRE/ERROR) and TXC */
		q->QSPI_INTENCLR = QSPI_INTENCLR_DRE_Msk | QSPI_INTENCLR_RXC_Msk |
				   QSPI_INTENCLR_TXC_Msk | QSPI_INTENCLR_ERROR_Msk;
		data->is_last_byte_xfer_in_progress = false;

		/* Mark packet complete and cancel any pending timeout work */
		data->async_packet_complete = true;
		(void)k_work_cancel(&data->async_timeout_work);

		/* Async transfer complete - defer to workqueue thread */
		data->async_result = 0;
		ret = k_work_submit(&data->async_packet_work);
		if (ret < 0) {
			LOG_ERR("Failed to submit async work(SPI mode TXC ISR): %d", ret);
		}
	}
}

/*
 * Handle SPI mode ISR (RXC/DRE/TXC/ERROR interrupts).
 */
static void mspi_isr_handle_spi_mode(const struct device *dev, uint32_t flags)
{
	const struct mspi_sam_qspi_cfg *cfg = dev->config;
	struct mspi_sam_qspi_data *data = dev->data;
	struct mspi_context *ctx = &data->ctx;
	const struct mspi_xfer *xfer = &data->ctx.xfer;
	qspi_registers_t *q = cfg->reg_cfg.regs;
	const struct mspi_xfer_packet *packet;

	int ret;

	/* Safety check: callback_ctx should never be NULL in async ISR, but verify */
	if (ctx->callback_ctx == NULL) {
		LOG_ERR("ISR called with NULL callback_ctx - disabling all interrupts");
		qspi_disable_all_interrupts(q);
		return;
	}

	packet = ctx->callback_ctx->mspi_evt.evt_data.packet;

	/* Handle error flags */
	if ((flags & QSPI_INTFLAG_ERROR_Msk) != 0) {
		q->QSPI_INTFLAG = QSPI_INTFLAG_ERROR_Msk;

		data->is_last_byte_xfer_in_progress = false;
		/* Disable all interrupts - transfer will be aborted */
		qspi_disable_all_interrupts(q);
		/* The frame is open: CS is held low by CSMODE.LASTXFER until CTRLA.LASTXFER */
		qspi_spi_abort_frame(q);
		data->async_result = -EIO;

		/* The packet failed. Mark it complete and cancel a queued timeout work.
		 * Otherwise that work runs first and reports MSPI_BUS_TIMEOUT instead
		 * of this error.
		 */
		data->async_packet_complete = true;
		(void)k_work_cancel(&data->async_timeout_work);

		ret = k_work_submit(&data->async_packet_work);
		if (ret < 0) {
			LOG_ERR("Failed to submit async work(SPI mode ERROR ISR): %d", ret);
		}
		return;  /* Don't process other flags after error */
	}

	/* RXC: Received data available */
	if ((flags & QSPI_INTFLAG_RXC_Msk) != 0) {
		ret = mspi_isr_spi_handle_rxc(q, &data->qspi_obj, packet);

		if (ret != 0) {
			data->is_last_byte_xfer_in_progress = false;
			qspi_disable_all_interrupts(q);
			/* End the frame (CTRLA.LASTXFER), as in the ERROR branch */
			qspi_spi_abort_frame(q);
			data->async_result = ret;

			/* The packet failed. Mark it complete and cancel a queued timeout work.
			 * Otherwise that work runs first and reports MSPI_BUS_TIMEOUT instead
			 * of this error.
			 */
			data->async_packet_complete = true;
			(void)k_work_cancel(&data->async_timeout_work);

			ret = k_work_submit(&data->async_packet_work);
			if (ret < 0) {
				LOG_ERR("Failed to submit async work(SPI mode RXC ERROR): %d", ret);
			}
			return;
		}
	}

	/* DRE: Data register empty - ready to transmit */
	if ((flags & QSPI_INTFLAG_DRE_Msk) != 0) {
		ret = mspi_isr_spi_handle_dre(q, data, xfer, packet);

		if (ret != 0) {
			data->is_last_byte_xfer_in_progress = false;
			qspi_disable_all_interrupts(q);
			/* End the frame (CTRLA.LASTXFER), as in the ERROR branch */
			qspi_spi_abort_frame(q);
			data->async_result = ret;

			/* The packet failed. Mark it complete and cancel a queued timeout work.
			 * Otherwise that work runs first and reports MSPI_BUS_TIMEOUT instead
			 * of this error.
			 */
			data->async_packet_complete = true;
			(void)k_work_cancel(&data->async_timeout_work);

			ret = k_work_submit(&data->async_packet_work);
			if (ret < 0) {
				LOG_ERR("Failed to submit async work(SPI mode DRE ERROR): %d", ret);
			}
			return;
		}
	}

	/* TXC: Transfer complete */
	if (((flags & QSPI_INTFLAG_TXC_Msk) != 0) &&
	    (data->is_last_byte_xfer_in_progress)) {
		mspi_isr_spi_handle_txc(q, data, ctx, xfer, packet);
	}

	/* Enable TXC interrupt for last byte */
	if (data->is_last_byte_xfer_in_progress) {
		q->QSPI_INTENSET = QSPI_INTENSET_TXC_Msk;
	}
}

/*
 * MSPI interrupt handler - dispatches to mode-specific handlers.
 */
static void qspi_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct mspi_sam_qspi_cfg *cfg = dev->config;
	qspi_registers_t *q = cfg->reg_cfg.regs;
	uint32_t flags = q->QSPI_INTFLAG;

	/* CTRLB.MODE: set before INTENSET, restored after INTENCLR (last packet or timeout) */
	if ((q->QSPI_CTRLB & QSPI_CTRLB_MODE_Msk) != 0) {
		mspi_isr_handle_serial_mode(dev, flags);
	} else {
		mspi_isr_handle_spi_mode(dev, flags);
	}
}

static inline int qspi_validate_controller(const struct device *controller)
{
	if ((controller == NULL) || (controller->config == NULL) ||
	    (controller->data == NULL)) {
		LOG_ERR("Invalid QSPI controller");
		return -EINVAL;
	}

	return 0;
}

/*
 * Disable/De-initialize features of QSPI.
 * This function disables the QSPI module and in future may disable power control.
 *
 * Takes controller (pointer to the MSPI device structure).
 *
 * Returns 0 on success, negative error on failure.
 */
static int qspi_deinit(const struct device *controller)
{
	const struct mspi_sam_qspi_cfg *cfg;
	int ret;

	qspi_registers_t *q;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	cfg = controller->config;
	q = cfg->reg_cfg.regs;

	if (q == NULL) {
		LOG_ERR("QSPI register pointer is NULL");
		return -EINVAL;
	}

	/* disable QSPI(try to call fn for this and use data->mspiHandle as argument in that) */
	ret = qspi_set_enabled(q, false);

	return ret;
}

/*
 * Register an MSPI bus event callback for a controller / target pair.
 *
 * Associates a user callback with the specified MSPI controller and device ID
 * so it is invoked when the given bus event type occurs (e.g., transfer
 * completion, error, or status change).
 *
 * The driver saves cb and ctx. When evt_type occurs, it fills in
 * ctx->mspi_evt (event type, packet, packet index, status) and calls cb with
 * ctx. cb is called only for async transfers, from the driver's work handlers
 * (mspi_async_start_work_handler(), mspi_async_packet_work_handler(),
 * mspi_async_timeout_work_handler()) on the system work queue, while ctx.lock is
 * still held by the transfer that raised the event. cb must be short and must not
 * call mspi_transceive() (it waits forever for ctx.lock, which its own transfer
 * releases only after cb returns) or mspi_dev_config(), mspi_config(),
 * mspi_timing_config(), mspi_memmap_config(), mspi_scramble_config() or
 * mspi_register_callback() (each waits CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE ms
 * for ctx.lock and then returns -EBUSY, stalling the work queue for that time).
 * An async mspi_transceive() returns -EINVAL unless cb and ctx are registered for
 * MSPI_BUS_XFER_COMPLETE. If a callback was previously registered for the same
 * {controller, dev_id, evt_type}, the new one replaces it. Passing cb = NULL and
 * ctx = NULL removes it. cb and ctx are stored with ctx.lock held, so this call
 * waits up to CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE ms for a running transfer
 * to end, and a transfer always uses the pair registered when it started.
 *
 * Takes controller (MSPI controller device handle), dev_id (target device
 * identifier on the MSPI bus), evt_type (event to subscribe to), cb (callback
 * function to invoke on evt_type, or NULL to unregister), and ctx (user context
 * passed back to cb, NULL if and only if cb is NULL).
 *
 * Returns 0 on success, -EINVAL for a NULL dev_id, exactly one of cb and ctx
 * being NULL, an invalid controller or an out-of-range device index, -ENOTSUP
 * if callbacks are not supported for evt_type or backend, or -EBUSY if a
 * transfer still holds the bus after that time.
 */
static int mspi_mchp_register_callback(const struct device *controller,
				       const struct mspi_dev_id *dev_id,
				       const enum mspi_bus_event evt_type,
				       mspi_callback_handler_t cb,
				       struct mspi_callback_context *ctx)
{
	const struct mspi_sam_qspi_cfg *config;
	struct mspi_sam_qspi_data *data;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	if (dev_id == NULL) {
		LOG_ERR("%s: Device ID must be non-NULL", __func__);
		return -EINVAL;
	}

	if ((cb == NULL) != (ctx == NULL)) {
		LOG_ERR("%s: Callback function and context must both be set or both be NULL",
			__func__);
		return -EINVAL;
	}

	config = controller->config;
	data = controller->data;

	if (dev_id->dev_idx >= config->num_children) {
		LOG_ERR("%s: Invalid device index %u (max %u)", __func__,
			dev_id->dev_idx, config->num_children - 1);
		return -EINVAL;
	}

	if (evt_type != MSPI_BUS_XFER_COMPLETE &&
	    evt_type != MSPI_BUS_ERROR &&
	    evt_type != MSPI_BUS_TIMEOUT) {
		LOG_ERR("%s: callback type %d not supported", __func__, evt_type);
		return -ENOTSUP;
	}

	/* A transfer holds ctx.lock from mspi_transceive() until after its last
	 * callback, so it can never see a half-written cb/ctx pair.
	 */
	if (k_sem_take(&data->ctx.lock, QSPI_CFG_LOCK_TIMEOUT) != 0) {
		LOG_ERR("%s: Bus busy", __func__);
		return -EBUSY;
	}

	data->cbs[dev_id->dev_idx][evt_type] = cb;
	data->cb_ctxs[dev_id->dev_idx][evt_type] = ctx;

	k_sem_give(&data->ctx.lock);

	return 0;
}

/*
 * Check a device configuration without touching the hardware.
 *
 * Runs every range and combination check first, so that a bad request is
 * rejected before any register is written. Settings that are not in the mask
 * keep the child's stored value (st). The child's resting engine is decided
 * here from the effective CPP mode: CPP mode 0 rests in serial memory mode,
 * any other CPP mode rests in SPI mode.
 *
 * Takes controller (MSPI controller device), dev_id (target child), mask
 * (fields to apply), cfg (requested configuration), st (the child's saved
 * state), and resting_serial (output: true if the child rests in serial
 * memory mode after this configuration).
 *
 * Returns 0 on success, -EINVAL for an invalid value or combination, or
 * -ENOTSUP for a value this controller cannot do.
 */
static int qspi_validate_dev_cfg(const struct device *controller, const struct mspi_dev_id *dev_id,
				 uint32_t mask, const struct mspi_dev_cfg *cfg,
				 const struct mspi_mchp_cached_hw_cfg *st, bool *resting_serial)
{
	const struct mspi_sam_qspi_cfg *ccfg = controller->config;
	enum mspi_cpp_mode cpp = st->cpp;
	enum mspi_data_rate data_rate = st->data_rate;
	uint8_t width;
	int ret;

	ret = mspi_check_cmd_length(mask, cfg);
	if (ret != 0) {
		return ret;
	}

	ret = mspi_check_cs_polarity(mask, cfg);
	if (ret != 0) {
		return ret;
	}

	ret = mspi_check_dqs_support(mask, cfg);
	if (ret != 0) {
		return ret;
	}

	ret = mspi_check_read_write_cmd(mask, cfg);
	if (ret != 0) {
		return ret;
	}

	ret = mspi_check_mem_bound(mask, cfg);
	if (ret != 0) {
		return ret;
	}

	ret = mspi_check_cs_index_limit(mask, dev_id, ccfg);
	if (ret != 0) {
		return ret;
	}

	if (((mask & MSPI_DEVICE_CONFIG_FREQUENCY) != 0) &&
	    ((cfg->freq == 0) || (cfg->freq > ccfg->mspicfg.max_freq))) {
		LOG_ERR("Invalid frequency %u", cfg->freq);
		return -EINVAL;
	}

	if ((mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0) {
		ret = qspi_io_mode_to_width(cfg->io_mode, &width);
		if (ret != 0) {
			return ret;
		}
	}

	if ((mask & MSPI_DEVICE_CONFIG_CPP) != 0) {
		if (cfg->cpp > MSPI_CPP_MODE_3) {
			LOG_ERR("Invalid CPP mode");
			return -EINVAL;
		}
		cpp = cfg->cpp;
	}

	if (((mask & MSPI_DEVICE_CONFIG_ADDR_LEN) != 0) &&
	    (cfg->addr_length > MCHP_HAL_MSPI_ADDR_4_BYTE)) {
		LOG_ERR("Invalid address length %u", cfg->addr_length);
		return -EINVAL;
	}

	if ((mask & MSPI_DEVICE_CONFIG_DATA_RATE) != 0) {
		switch (cfg->data_rate) {
		case MSPI_DATA_RATE_SINGLE:
		case MSPI_DATA_RATE_S_S_D:
			break;

		case MSPI_DATA_RATE_S_D_D:
			LOG_ERR("S_D_D not supported: DDR applies to data phase only "
				"(no per-phase DDR control)");
			return -ENOTSUP;

		case MSPI_DATA_RATE_DUAL:
			LOG_ERR("Full DDR not supported: DDR is read-only on this MCU");
			return -ENOTSUP;

		default:
			LOG_ERR("Unknown data rate: %d", cfg->data_rate);
			return -EINVAL;
		}
		data_rate = cfg->data_rate;
	}

	/* DDR exists only in serial memory mode, which needs CPP mode 0 */
	if ((data_rate == MSPI_DATA_RATE_S_S_D) && (cpp != MSPI_CPP_MODE_0)) {
		LOG_ERR("S_S_D data rate requires CPP mode 0 (serial memory mode)");
		return -EINVAL;
	}

	*resting_serial = (cpp == MSPI_CPP_MODE_0);

	return 0;
}

/*
 * Program the data rate (INSTRFRAME.DDREN).
 *
 * Called only after qspi_validate_dev_cfg() accepted the request, so the data
 * rate is SINGLE, or S_S_D on a CPP mode 0 child. The baud rate is not touched
 * here: SCK is always CLK_QSPI_AHB / (BAUD + 1), in SDR and in DDR
 * (datasheet 37.6.4), so it comes from mspi_set_baud() for both data rates.
 * DDR only needs CLK_QSPI2X_AHB running before DDREN is set (37.6.3).
 *
 * Takes mask (MSPI_DEVICE_CONFIG_DATA_RATE), cfg (device configuration),
 * ccfg (controller configuration), and q (QSPI registers).
 *
 * Returns 0 on success, or a negative error code if the AHB2X clock fails.
 */
static int qspi_program_data_rate(uint32_t mask, const struct mspi_dev_cfg *cfg,
				  const struct mspi_sam_qspi_cfg *ccfg, qspi_registers_t *q)
{
	int ret;

	if ((mask & MSPI_DEVICE_CONFIG_DATA_RATE) == 0) {
		return 0;
	}

	if (cfg->data_rate == MSPI_DATA_RATE_SINGLE) {
		q->QSPI_INSTRFRAME &= ~QSPI_INSTRFRAME_DDREN_Msk;
		return 0;
	}

	/* S_S_D: CLK_QSPI2X_AHB clock must be enabled before enabling the DDREN bit */
	ret = clock_control_on(DEVICE_DT_GET(CLOCK_NODE), ccfg->mspi_clock.mclk_ahb2x);
	if ((ret != 0) && (ret != -EALREADY)) {
		LOG_ERR("MCLK AHB2X not ready");
		return ret;
	}

	if (clock_control_get_status(DEVICE_DT_GET(CLOCK_NODE), ccfg->mspi_clock.mclk_ahb2x) !=
	    CLOCK_CONTROL_STATUS_ON) {
		LOG_ERR("MCLK AHB2X is not ON");
		return -EINVAL;
	}

	/* Enable double data rate (DDREN) for S_S_D transfers */
	q->QSPI_INSTRFRAME |= QSPI_INSTRFRAME_DDREN_Msk;

	return 0;
}

/*
 * Write the register steps of a checked device configuration.
 *
 * Disables QSPI, writes the requested fields, leaves the controller in the
 * child's resting engine and enables QSPI again. Stops at the first failing
 * step; the caller (qspi_program_dev_cfg) undoes a partial write.
 *
 * Takes controller (MSPI controller device), mask (fields to apply), cfg
 * (configuration already accepted by qspi_validate_dev_cfg), and
 * resting_serial (engine to rest in).
 *
 * Returns 0 on success, negative error code from the failing step.
 */
static int qspi_write_dev_regs(const struct device *controller, uint32_t mask,
			       const struct mspi_dev_cfg *cfg, bool resting_serial)
{
	const struct mspi_sam_qspi_cfg *ccfg = controller->config;
	qspi_registers_t *q = ccfg->reg_cfg.regs;
	int ret;

	/* disable QSPI before changing QSPI registers */
	ret = qspi_set_enabled(q, false);
	if (ret != 0) {
		LOG_ERR("QSPI disablement failed");
		return ret;
	}

	ret = mspi_set_baud(mask, cfg, ccfg, q);
	if (ret != 0) {
		LOG_ERR("mspi_set_baud failed");
		return ret;
	}

	ret = mspi_set_width(mask, cfg, q);
	if (ret != 0) {
		LOG_ERR("mspi_set_width failed");
		return ret;
	}

	ret = qspi_program_data_rate(mask, cfg, ccfg, q);
	if (ret != 0) {
		return ret;
	}

	ret = set_clock_pol_pha(mask, cfg, q);
	if (ret != 0) {
		LOG_ERR("set_clock_pol_pha failed");
		return ret;
	}

	mspi_set_addr_length(mask, cfg, q);
	mspi_set_dummy(mask, cfg, q);

	/* Rest in the child's engine: serial memory mode for CPP mode 0, else SPI mode */
	qspi_set_engine(q, resting_serial);

	if (qspi_is_cs_deassert(q) == false) {
		LOG_ERR("CS line not de-asserted");
		return -EIO;
	}

	ret = qspi_set_enabled(q, true);
	if (ret != 0) {
		LOG_ERR("QSPI enablement failed!");
	}

	return ret;
}

/*
 * Write a checked device configuration into the QSPI registers.
 *
 * If any register step fails, the child's last good registers are loaded back
 * from its saved copy and QSPI is enabled again, so a failed call never leaves
 * the controller disabled or half-configured. A child that was never
 * configured has no saved copy; then QSPI is only enabled again.
 *
 * Takes controller (MSPI controller device), mask (fields to apply), cfg
 * (configuration already accepted by qspi_validate_dev_cfg), st (the child's
 * saved state, used for the rollback), and resting_serial (engine to rest in).
 *
 * Returns 0 on success, negative error code on failure (after the rollback).
 */
static int qspi_program_dev_cfg(const struct device *controller, uint32_t mask,
				const struct mspi_dev_cfg *cfg,
				const struct mspi_mchp_cached_hw_cfg *st, bool resting_serial)
{
	const struct mspi_sam_qspi_cfg *ccfg = controller->config;
	qspi_registers_t *q = ccfg->reg_cfg.regs;
	int ret;

	ret = qspi_write_dev_regs(controller, mask, cfg, resting_serial);
	if (ret != 0) {
		if (st->is_configured) {
			(void)qspi_restore_hw(q, st);
		} else {
			(void)qspi_set_enabled(q, true);
		}
	}

	return ret;
}

/*
 * Make a child the active device on the bus (internal).
 *
 * Releases the previous child's GPIO chip select and loads the new child's
 * saved registers, if it has any. The previous child's copy does not need
 * saving: every register change for a child ends with a snapshot, so while
 * ctx.lock is free the registers already equal the active child's copy.
 * Switching to the already active child changes nothing. A failed switch leaves
 * active_regs_valid false, so the next switch reloads, even for the same child.
 *
 * Takes controller (MSPI controller device) and dev_idx (chip select of the
 * child, already checked to be below num_children).
 *
 * Returns 0 on success, or the error from releasing the old chip select or from
 * loading the new child's saved registers.
 */
static int qspi_bus_switch(const struct device *controller, uint16_t dev_idx)
{
	const struct mspi_sam_qspi_cfg *cfg = controller->config;
	struct mspi_sam_qspi_data *data = controller->data;
	int ret;

	if ((dev_idx == data->active_dev_idx) && data->active_regs_valid) {
		return 0;
	}

	ret = gpio_cs_deassert(controller, data->active_dev_idx);
	if (ret != 0) {
		LOG_ERR("Failed to de-assert CS for device %d: %d", data->active_dev_idx, ret);
		return ret;
	}

	/* Until the load below succeeds, the registers may hold another child's values */
	data->active_regs_valid = false;

	if (data->hw_cache[dev_idx].is_configured) {
		ret = qspi_restore_hw(cfg->reg_cfg.regs, &data->hw_cache[dev_idx]);
		if (ret != 0) {
			LOG_ERR("Failed to load saved config for device %d: %d", dev_idx, ret);
			return ret;
		}
		LOG_DBG("Restored cached config for device %d", dev_idx);
	}

	data->active_dev_idx = dev_idx;
	data->active_regs_valid = true;

	return 0;
}

/*
 * Switch to a child, write a checked configuration and save the result.
 *
 * Takes controller (MSPI controller device), dev_idx (chip select of the
 * child), mask (fields to apply), cfg (configuration already accepted by
 * qspi_validate_dev_cfg), and resting_serial (engine to rest in).
 *
 * Returns 0 on success, negative error code on failure.
 */
static int qspi_configure_child(const struct device *controller, uint16_t dev_idx, uint32_t mask,
				const struct mspi_dev_cfg *cfg, bool resting_serial)
{
	const struct mspi_sam_qspi_cfg *ccfg = controller->config;
	struct mspi_sam_qspi_data *data = controller->data;
	struct mspi_mchp_cached_hw_cfg *st = &data->hw_cache[dev_idx];
	int ret;

	ret = qspi_bus_switch(controller, dev_idx);
	if (ret != 0) {
		return ret;
	}

	ret = qspi_program_dev_cfg(controller, mask, cfg, st, resting_serial);
	if (ret != 0) {
		return ret;
	}

	/* Commit the settings only now that the hardware writes succeeded */
	if ((mask & MSPI_DEVICE_CONFIG_CPP) != 0) {
		st->cpp = cfg->cpp;
	}
	if ((mask & MSPI_DEVICE_CONFIG_IO_MODE) != 0) {
		st->io_mode = cfg->io_mode;
	}
	if ((mask & MSPI_DEVICE_CONFIG_DATA_RATE) != 0) {
		st->data_rate = cfg->data_rate;
	}

	qspi_snapshot_hw(ccfg->reg_cfg.regs, st);

	return 0;
}

/*
 * Apply a device configuration to one child (internal).
 *
 * Called with ctx.lock held, or during init. Order: find the child, check
 * the request, (first-time only) apply the child's devicetree settings,
 * then switch to the child, write the registers and save them. On return the
 * child is the active device and its saved copy matches the registers.
 *
 * Takes controller (MSPI controller device), dev_id (target child), mask
 * (fields to apply), and cfg (requested configuration).
 *
 * Returns 0 on success, -ENODEV for an unknown child, or the error from the
 * check or write pass.
 */
static int qspi_apply_dev_cfg(const struct device *controller, const struct mspi_dev_id *dev_id,
			      uint32_t mask, const struct mspi_dev_cfg *cfg)
{
	const struct mspi_sam_qspi_cfg *ccfg = controller->config;
	struct mspi_sam_qspi_data *data = controller->data;
	const struct mspi_child_cfg *child;
	struct mspi_mchp_cached_hw_cfg *st;
	bool resting_serial;
	bool dt_resting_serial;
	uint16_t pos;
	int ret;

	ret = mspi_find_child_pos(ccfg, dev_id->dev_idx, &pos);
	if (ret != 0) {
		return ret;
	}
	child = &ccfg->child_cfg[pos];

	/* Safe: qspi_reset_dev_state() checked every child's reg is below num_children */
	st = &data->hw_cache[dev_id->dev_idx];

	ret = qspi_validate_dev_cfg(controller, dev_id, mask, cfg, st, &resting_serial);
	if (ret != 0) {
		return ret;
	}

	if ((st->is_configured == false) && (mask != MSPI_DEVICE_CONFIG_ALL)) {
		/* Never configured (e.g. after a failed re-init): start from the
		 * devicetree settings, so the fields outside the mask do not come
		 * from another child's registers.
		 */
		ret = qspi_validate_dev_cfg(controller, &child->id, MSPI_DEVICE_CONFIG_ALL,
					    &child->cfg, st, &dt_resting_serial);
		if (ret == 0) {
			ret = qspi_configure_child(controller, dev_id->dev_idx,
						   MSPI_DEVICE_CONFIG_ALL, &child->cfg,
						   dt_resting_serial);
		}
		if (ret != 0) {
			return ret;
		}
	}

	return qspi_configure_child(controller, dev_id->dev_idx, mask, cfg, resting_serial);
}

/*
 * Make sure the controller holds a child's settings before a transfer.
 *
 * Loads the child's saved registers, or, if the child was never configured,
 * applies its devicetree settings first. No data is transferred here.
 * Never calls the public dev_config (ctx.lock is already held by transceive).
 *
 * Takes controller (MSPI controller device) and dev_idx (chip select of the
 * child, already checked to be below num_children).
 *
 * Returns 0 on success, negative error code on failure.
 */
static int qspi_activate_device(const struct device *controller, uint16_t dev_idx)
{
	const struct mspi_sam_qspi_cfg *cfg = controller->config;
	struct mspi_sam_qspi_data *data = controller->data;
	uint16_t pos;
	int ret;

	if (data->hw_cache[dev_idx].is_configured) {
		return qspi_bus_switch(controller, dev_idx);
	}

	ret = mspi_find_child_pos(cfg, dev_idx, &pos);
	if (ret != 0) {
		return ret;
	}

	LOG_DBG("Configuring device %d from devicetree", dev_idx);

	return qspi_apply_dev_cfg(controller, &cfg->child_cfg[pos].id, MSPI_DEVICE_CONFIG_ALL,
				  &cfg->child_cfg[pos].cfg);
}

/*
 * Device-specific configuration for QSPI module.
 *
 * Sets device specific parameters such as frequency/baud rate, width of
 * instruction/address/data, data rate, clock polarity/phase, chip select
 * polarity, dummy cycles, read/write commands, command/address length and
 * memory boundary. All checks run before any register is written. On success
 * the device becomes the active device and its saved register copy is
 * refreshed. The CPP mode also selects the device's resting engine: CPP mode 0
 * rests in serial memory mode, any other CPP mode rests in SPI mode.
 *
 * Takes controller (pointer to the MSPI device structure), dev_id (pointer
 * to the MSPI device ID structure), param_mask (bitmask of parameters to
 * configure), and cfg (pointer to the MSPI device configuration structure,
 * may be NULL when param_mask is MSPI_DEVICE_CONFIG_NONE).
 *
 * Waits up to CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE ms for a running
 * transfer to release the bus (ctx.lock).
 *
 * Returns 0 on success, -EBUSY if a transfer still holds the bus after that
 * time, or another negative error code on failure.
 */
static int mspi_mchp_dev_config(const struct device *controller, const struct mspi_dev_id *dev_id,
				const enum mspi_dev_cfg_mask param_mask,
				const struct mspi_dev_cfg *cfg)
{
	struct mspi_sam_qspi_data *data;
	int ret;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	if (dev_id == NULL) {
		LOG_ERR("NULL device ID");
		return -EINVAL;
	}

	/* Nothing to change (e.g. flash_mspi_nor acquiring the bus) */
	if (param_mask == MSPI_DEVICE_CONFIG_NONE) {
		return 0;
	}

	if (cfg == NULL) {
		LOG_ERR("NULL device configuration");
		return -EINVAL;
	}

	data = controller->data;

	/* Wait for a running transfer: the configuration rewrites BAUD/CTRLB/INSTRFRAME */
	if (k_sem_take(&data->ctx.lock, QSPI_CFG_LOCK_TIMEOUT) != 0) {
		LOG_ERR("%s: Bus busy", __func__);
		return -EBUSY;
	}

	ret = qspi_apply_dev_cfg(controller, dev_id, (uint32_t)param_mask, cfg);

	k_sem_give(&data->ctx.lock);

	return ret;
}

/*
 * Configure the delay timing of the active child.
 *
 * Writes BAUD.DLYBS, CTRLB.DLYCS and CTRLB.DLYBCT for the fields set in
 * param_mask. These fields live in the controller, so they apply to whichever
 * child is active. The new values are saved in the active child's register
 * copy only; the other children keep their own devicetree delays, which are
 * loaded again when the driver switches to them.
 *
 * Waits up to CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE ms for a running
 * transfer to release the bus (ctx.lock). If an earlier switch failed, the
 * active child's saved registers are loaded again first.
 *
 * Takes controller (pointer to the MSPI device structure), dev_id (pointer to
 * the MSPI device ID structure, unused: the delays apply to the active child),
 * param_mask (bitmask of timing parameters to configure), and cfg (pointer to
 * timing configuration).
 *
 * Returns 0 on success, -EBUSY if a transfer still holds the bus after that
 * time, or another negative error code on failure.
 */
static int mspi_mchp_timing_config(const struct device *controller,
				   const struct mspi_dev_id *dev_id,
				   const uint32_t param_mask, void *cfg)
{
	const struct mspi_sam_qspi_cfg *config;
	struct mspi_sam_qspi_data *data;
	qspi_registers_t *q;
	uint32_t supported_delay_masks;
	struct mchp_qspi_timing_cfg *timing_params;
	struct mspi_mchp_cached_hw_cfg *st;
	int ret;

	ARG_UNUSED(dev_id); /* The delays apply to the active child */

	if (param_mask == 0) {
		LOG_WRN("No timing to configure");
		return 0;
	}

	supported_delay_masks = MSPI_MCHP_TIMING_DLYBS |
									 MSPI_MCHP_TIMING_DLYCS |
									 MSPI_MCHP_TIMING_DLYBCT;

	timing_params = (struct mchp_qspi_timing_cfg *)cfg;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	config = controller->config;
	data = controller->data;
	q = config->reg_cfg.regs;

	if (timing_params == NULL) {
		LOG_ERR("NULL delay configuration input");
		return -EINVAL;
	}

	if ((param_mask & ~(supported_delay_masks)) != 0) {
		LOG_ERR("Invalid delay parameter masks");
		return -ENOTSUP;
	}

	if (k_sem_take(&data->ctx.lock, QSPI_CFG_LOCK_TIMEOUT) != 0) {
		LOG_ERR("%s: Bus busy", __func__);
		return -EBUSY;
	}

	/* A failed switch can leave another child's registers in the controller: reload the
	 * active child first, so the delays go into its registers and its saved copy.
	 */
	ret = qspi_bus_switch(controller, data->active_dev_idx);
	if (ret != 0) {
		k_sem_give(&data->ctx.lock);
		return ret;
	}

	/* BAUD and CTRLB are not enable-protected (datasheet 37.8.2, 37.8.3: PAC
	 * write-protection only), and no transfer runs while ctx.lock is held,
	 * so QSPI stays enabled.
	 */
	if ((param_mask & MSPI_MCHP_TIMING_DLYBS) != 0) {
		q->QSPI_BAUD = ((q->QSPI_BAUD) & ~(QSPI_BAUD_DLYBS_Msk)) |
			       QSPI_BAUD_DLYBS(timing_params->dlybs);
	}

	if ((param_mask & MSPI_MCHP_TIMING_DLYCS) != 0) {
		q->QSPI_CTRLB = ((q->QSPI_CTRLB) & ~(QSPI_CTRLB_DLYCS_Msk)) |
					QSPI_CTRLB_DLYCS(timing_params->dlycs);
	}

	if ((param_mask & MSPI_MCHP_TIMING_DLYBCT) != 0) {
		q->QSPI_CTRLB = ((q->QSPI_CTRLB) & ~(QSPI_CTRLB_DLYBCT_Msk)) |
					QSPI_CTRLB_DLYBCT(timing_params->dlybct);
	}

	/* Keep the active child's saved copy equal to the registers, so a
	 * rollback or a switch back to this child keeps the new delays. A child
	 * with no copy yet is skipped: its first configuration saves the copy.
	 */
	st = &data->hw_cache[data->active_dev_idx];
	if (st->is_configured) {
		qspi_snapshot_hw(q, st);
	}

	k_sem_give(&data->ctx.lock);

	return 0;
}

/*
 * Write one child's devicetree delays into the controller (boot and re_init).
 *
 * dlybs/dlycs/dlybct come from the child node (MSPI_MCHP_CHILD_CFG, 0 when the
 * property is absent) and go into BAUD.DLYBS, CTRLB.DLYCS and CTRLB.DLYBCT.
 * They are written even when 0, so a child never keeps the previous child's
 * delays. 0 is a defined hardware setting for DLYBS (half an SCK period) and
 * DLYBCT (no delay). DLYCS 0 would give only one CLK_QSPI_AHB period, so
 * QSPI_DLYCS_DEFAULT is written instead. CTRLB.WDRBT (Wait
 * Data Read Before Transfer) is always set. BAUD and CTRLB are not
 * enable-protected, so QSPI may stay enabled. The caller then runs
 * qspi_apply_dev_cfg(), whose snapshot saves these fields for the child.
 */
static void qspi_apply_timing(qspi_registers_t *q, const struct mspi_child_cfg *child)
{
	uint32_t dlycs = (child->dlycs != 0U) ? child->dlycs : QSPI_DLYCS_DEFAULT;

	q->QSPI_BAUD = (q->QSPI_BAUD & ~QSPI_BAUD_DLYBS_Msk) | QSPI_BAUD_DLYBS(child->dlybs);

	q->QSPI_CTRLB = (q->QSPI_CTRLB & ~(QSPI_CTRLB_DLYCS_Msk | QSPI_CTRLB_DLYBCT_Msk)) |
			QSPI_CTRLB_DLYCS(dlycs) | QSPI_CTRLB_DLYBCT(child->dlybct) |
			QSPI_CTRLB_WDRBT_Msk;
}

/*
 * Configure every child from devicetree (boot and re_init).
 *
 * For each child in devicetree order: write its delays, then apply its full
 * devicetree configuration. Must run right after qspi_reset_dev_state(): no
 * child has a saved copy yet, so qspi_bus_switch() loads nothing over the
 * delays just written, and each child's snapshot holds its own delays. On
 * success the last child is the active device and every hw_cache entry is
 * valid. On failure the active child's saved registers are loaded back, so
 * the failed child's delays are not left behind.
 *
 * Returns 0 on success, negative error code on failure.
 */
static int mspi_apply_child_configs(const struct device *controller)
{
	const struct mspi_sam_qspi_cfg *cfg;
	struct mspi_sam_qspi_data *data;
	const struct mspi_child_cfg *child;
	struct mspi_mchp_cached_hw_cfg *active;
	qspi_registers_t *q;
	int ret;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	cfg = controller->config;
	data = controller->data;
	q = cfg->reg_cfg.regs;

	if ((cfg->child_cfg == NULL) || (cfg->num_children == 0U)) {
		LOG_ERR("No children or invalid child configuration");
		return -EINVAL;
	}

	for (uint16_t i = 0U; i < cfg->num_children; i++) {
		child = &cfg->child_cfg[i];

		qspi_apply_timing(q, child);

		ret = qspi_apply_dev_cfg(controller, &child->id, MSPI_DEVICE_CONFIG_ALL,
					 &child->cfg);
		if (ret != 0) {
			LOG_ERR("Device config failed for dev_idx %d: %d", child->id.dev_idx, ret);
			active = &data->hw_cache[data->active_dev_idx];
			if (active->is_configured) {
				qspi_restore_hw(q, active);
			}
			return ret;
		}
	}

	return 0;
}

/* MSPI hardware intializer
 * Enable APB clock
 * Enable AHB clock
 * Configure QSPI controller pins
 * Reset QSPI controller
 * Clear and disable all QSPI interrupts
 */

static int qspi_hw_init(const struct device *controller)
{
	const struct mspi_sam_qspi_cfg *cfg;
	qspi_registers_t *q;
	const struct device *device_clk = DEVICE_DT_GET(CLOCK_NODE);
	int ret;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	cfg = controller->config;
	q = cfg->reg_cfg.regs;

	if (q == NULL) {
		LOG_ERR("QSPI register pointer is NULL");
		return -EINVAL;
	}

	if (cfg->pcfg == NULL) {
		LOG_ERR("Invalid pinctrl configuration");
		return -EINVAL;
	}

	if (device_is_ready(device_clk) == false) {
		LOG_WRN("Clocks not ready");
		return -ENODEV;
	}

	ret = clock_control_on(device_clk, cfg->mspi_clock.mclk_apb);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("MCLK APB not ready");
		return ret;
	}

	ret = clock_control_on(device_clk, cfg->mspi_clock.mclk_ahb);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("MCLK AHB not ready");
		return ret;
	}

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("Pin control apply state failed=%d", ret);
		return ret;
	}

	/* Initialize GPIO chip selects in software multi-peripheral mode */
	if (cfg->sw_multi_periph) {
		for (uint8_t i = 0; i < cfg->ce_gpios_len; i++) {
			const struct gpio_dt_spec *ce = &cfg->ce_gpios[i];

			if (ce->port == NULL) {
				continue;  /* Skip if no GPIO CS for this device */
			}

			if (device_is_ready(ce->port) == false) {
				LOG_ERR("GPIO port for CE[%d] not ready", i);
				return -ENODEV;
			}

			ret = gpio_pin_configure_dt(ce, GPIO_OUTPUT_INACTIVE);
			if (ret != 0) {
				LOG_ERR("Failed to configure CE[%d] GPIO: %d", i, ret);
				return ret;
			}
		}
	}

	ret = qspi_swrst(q);
	if (ret != 0) {
		LOG_ERR("QSPI software reset timed out=%d", ret);
		return ret;
	}
	qspi_clear_all_interrupts(q);
	qspi_disable_all_interrupts(q);

	return 0;
}

/*
 * Body of mspi_mchp_config(), run with ctx.lock held.
 *
 * Clears INTFLAG and disables every interrupt (INTENCLR). When re_init is set,
 * clears CTRLA.ENABLE (qspi_deinit), re-runs the hardware init (ends with
 * CTRLA.SWRST), seeds every child's saved state from devicetree again and
 * re-applies the child configurations. Then sets CTRLA.ENABLE and connects
 * the IRQ. ctx.lock means no transfer is running, so none of this can cut a
 * transfer short.
 *
 * Takes spec (pointer to the MSPI device tree specification, already checked).
 *
 * Returns 0 on success, negative error code on failure.
 */
static int qspi_config_locked(const struct mspi_dt_spec *spec)
{
	const struct mspi_sam_qspi_cfg *cfg = spec->bus->config;
	qspi_registers_t *q = cfg->reg_cfg.regs;
	int ret;

	qspi_clear_all_interrupts(q);
	qspi_disable_all_interrupts(q);

	if (spec->config.re_init) {
		ret = qspi_deinit(spec->bus);
		if (ret != 0) {
			LOG_ERR("Failed to de-initialize MSPI controller");
			return ret;
		}

		ret = qspi_hw_init(spec->bus);
		if (ret != 0) {
			LOG_ERR("Failed to re-initialize MSPI controller hardware");
			return ret;
		}

		ret = qspi_reset_dev_state(spec->bus);
		if (ret != 0) {
			LOG_ERR("Failed to reset MSPI children state");
			return ret;
		}

		ret = mspi_apply_child_configs(spec->bus);
		if (ret != 0) {
			LOG_ERR("Failed to re-initialize MSPI children hardware");
			return ret;
		}
	}

	ret = qspi_set_enabled(q, true);
	if (ret != 0) {
		return ret;
	}

	/* IRQ_CONNECT + irq_enable (mspi_mchp_irq_config_##inst) */
	cfg->irq_config_func(spec->bus);

	return 0;
}

/*
 * Controller-level configuration at runtime (mspi_config()).
 *
 * Checks the requested settings, then runs qspi_config_locked() with the bus
 * held: INTFLAG cleared, interrupts disabled, optional re_init, CTRLA.ENABLE set.
 *
 * Waits up to CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE ms for a running
 * transfer to release the bus (ctx.lock).
 *
 * Takes spec (pointer to the MSPI device tree specification).
 *
 * Returns 0 on success, -EBUSY if a transfer still holds the bus after that
 * time, or another negative error code on failure.
 */
static int mspi_mchp_config(const struct mspi_dt_spec *spec)
{
	const struct mspi_cfg *config;
	const struct mspi_sam_qspi_cfg *cfg;
	struct mspi_sam_qspi_data *data;
	int ret;

	if ((spec == NULL) || (spec->bus == NULL)) {
		LOG_ERR("Invalid(NULL) MSPI controller specs");
		return -EINVAL;
	}

	if ((spec->bus->config == NULL) || (spec->bus->data == NULL)) {
		LOG_ERR("Invalid(NULL) peripheral static/run-time configuration");
		return -EINVAL;
	}

	config = &spec->config;
	cfg = spec->bus->config;
	data = spec->bus->data;

	if (cfg->reg_cfg.regs == NULL) {
		LOG_ERR("QSPI register pointer is NULL");
		return -EINVAL;
	}
	if (cfg->irq_config_func == NULL) {
		LOG_ERR("Pointer to MSPI ISR is NULL");
		return -EINVAL;
	}

	/* Arguments sanity checks */
	if (config->channel_num > QSPI_MAX_CHANNEL_NUM) {
		LOG_ERR("%s: Channel number %u exceeds max %d", __func__,
			config->channel_num, QSPI_MAX_CHANNEL_NUM);
		return -ENOTSUP;
	}
	if (config->op_mode != MSPI_OP_MODE_CONTROLLER) {
		LOG_ERR("%s: Only controller mode supported (got %d)", __func__, config->op_mode);
		return -ENOTSUP;
	}
	if (config->max_freq > cfg->mspicfg.max_freq) {
		LOG_ERR("%s: Requested freq %u exceeds max %u", __func__,
			config->max_freq, cfg->mspicfg.max_freq);
		return -ENOTSUP;
	}
	if (config->dqs_support) {
		LOG_ERR("%s: DQS not supported on this hardware", __func__);
		return -ENOTSUP;
	}
	if (config->duplex != MSPI_HALF_DUPLEX) {
		LOG_ERR("%s: Only half-duplex supported (MSPI API limitation)", __func__);
		return -ENOTSUP;
	}

	/* Wait for a running transfer: the INTFLAG/INTENCLR writes would drop its
	 * INSTREND/RXC interrupt, and re_init resets the controller (CTRLA.SWRST)
	 */
	if (k_sem_take(&data->ctx.lock, QSPI_CFG_LOCK_TIMEOUT) != 0) {
		LOG_ERR("%s: Bus busy", __func__);
		return -EBUSY;
	}

	ret = qspi_config_locked(spec);

	k_sem_give(&data->ctx.lock);

	return ret;
}

#if defined(CONFIG_MSPI_MEMMAP)
/**
 * Check if memory access is within XIP bounds for the active device.
 * Returns 0 if allowed, negative error if rejected.
 * If XIP not enabled for this device, allows all operations (pass-through).
 */
static int mspi_check_memory_bounds(const struct mspi_sam_qspi_data *data,
				     const struct mspi_xfer_packet *packet)
{
	struct mspi_memmap_cfg *cfg;

	uint32_t start_address;
	uint32_t end_address;

	if (data == NULL) {
		LOG_ERR("%s: Data pointer is NULL", __func__);
		return -EINVAL;
	}

	cfg = &data->memmap_cfg[data->active_dev_idx];
	start_address = cfg->address_offset;
	end_address = start_address + cfg->size;

	/* verify is XIP flag is enabled or not for memory read*/
	if (((data->xip_enabled & BIT(data->active_dev_idx)) == 0) &&
		(packet->dir == MSPI_RX)) {
		LOG_DBG("Please enable xip_enable flag for memory read for the "
			"device id=%u", data->active_dev_idx);
		return 0;
	}

	/* Verify permissions for MSPI_RX */
	if ((packet->dir == MSPI_RX) &&
	    (data->memmap_cfg[data->active_dev_idx].permission !=
	     MSPI_MEMMAP_READ_ONLY)) {
		LOG_WRN("Permission not set to READ only memory read for the "
			"device id=%u", data->active_dev_idx);
		return 0;
	}

	/* Memory and address bounds check for memory read and memory write */

	/*1- Verify is packet address is within bounds of memory map address */
	if ((packet->address < start_address) || (packet->address > end_address)) {
		LOG_ERR("Address is out of bounds of memory map address");
		return -EINVAL;
	}

	/*2- Verify is packet size is within memory map bounds */
	if ((packet->address + packet->num_bytes > QSPI_MEM_BOUNDARY_MAX) ||
		(packet->address + packet->num_bytes > end_address)) {
		LOG_ERR("Packet size is out of memory map bounds");
		return -EINVAL;
	}
	return 0;

}
#endif

/* Block that the compiler can copy with LDM and STM */
struct qspi_burst {
	uint32_t w[8];
};

/*
 * 32-bit memcpy.
 *
 * This function copies memory in 32-bit chunks. Takes dest (pointer to
 * destination memory), src (pointer to source memory), and len (length
 * of data to copy in number of 32-bit words).
 *
 * Word-aligned buffers are copied 8 words at a time, as a structure: the
 * compiler copies it with LDM and STM, also with -Os. These fault on unaligned
 * addresses, so other buffers are copied one word at a time.
 */
static void qspi_memcpy_32bit(uint32_t *dest, uint32_t *src, uint32_t len)
{
	if (IS_PTR_ALIGNED(dest, uint32_t) && IS_PTR_ALIGNED(src, uint32_t)) {
		while (len >= 8U) {
			*(struct qspi_burst *)dest = *(struct qspi_burst *)src;
			dest += 8;
			src += 8;
			len -= 8U;
		}
	}

	while (len > 0) {
		*dest = *src;
		dest++;
		src++;
		len--;
	}
}

/*
 * 8-bit memcpy.
 *
 * This function copies memory in 8-bit chunks. Takes dest (pointer to
 * destination memory), src (pointer to source memory), and len (length
 * of data to copy in number of bytes).
 */

static void qspi_memcpy_8bit(uint8_t *dest, uint8_t *src, uint32_t len)
{
	while (len > 0) {
		*dest = *src;
		dest++;
		src++;
		len--;
	}
}

/*
 * Setup QSPI transfer.
 *
 * This function sets up a QSPI transfer.
 *
 * Takes trans (pointer to the transfer structure), tfr_type (transfer type),
 * and q (pointer to the QSPI registers).
 *
 * Returns true on successful configuration of the QSPI INSTR/INSTRFRAME
 * registers; false on failure.
 */
static bool qspi_setup_transfer(struct mchp_hal_mspi_pio_transfer *trans, uint32_t tfr_type,
				qspi_registers_t *q)
{
	uint32_t mask = 0;

	/* Set instruction address register if address and no data
	 * if address and data both are present,address is defined by QSPI memory map address
	 * thenbelow write is of no effect.
	 */
	q->QSPI_INSTRADDR = QSPI_INSTRADDR_ADDR(trans->device_addr);

	/* Set Instruction code register */
	q->QSPI_INSTRCTRL = (QSPI_INSTRCTRL_INSTR((uint32_t)trans->device_instr));

	/* Set Instruction Frame register */

	if (trans->send_addr) {
		if (trans->addrlen == MCHP_HAL_MSPI_ADDR_3_BYTE) {
			mask |= QSPI_INSTRFRAME_ADDRLEN_24BITS;
		}
		/* addrlen = 4 */
		else {
			mask |= QSPI_INSTRFRAME_ADDRLEN_32BITS;
		}
	}

	if (trans->direction == MSPI_RX) {
		mask |= QSPI_INSTRFRAME_DUMMYLEN((uint32_t)trans->rx_dummy);
	} else {
		mask |= QSPI_INSTRFRAME_DUMMYLEN((uint32_t)trans->tx_dummy);
	}

	mask |= QSPI_INSTRFRAME_INSTREN_Msk | QSPI_INSTRFRAME_ADDREN_Msk |
		QSPI_INSTRFRAME_DATAEN_Msk;

	mask |= QSPI_INSTRFRAME_TFRTYPE(tfr_type);

	/* Preserve WIDTH and DDREN bits from current INSTRFRAME */
	mask |= (q->QSPI_INSTRFRAME & (QSPI_INSTRFRAME_WIDTH_Msk | QSPI_INSTRFRAME_DDREN_Msk));

	q->QSPI_INSTRFRAME = mask;

	/* To synchronize APB and AHB accesses */
	(uint32_t)q->QSPI_INSTRFRAME;

	return true;
}

static inline bool qspi_wait_instrend(qspi_registers_t *q, const char *ctx)
{
	if (WAIT_FOR(((q->QSPI_INTFLAG & QSPI_INTFLAG_INSTREND_Msk) ==
		       QSPI_INTFLAG_INSTREND_Msk),
		      QSPI_EXTENDED_TIMEOUT_US, k_busy_wait(DELAY_US)) == 0) {
		LOG_ERR("QSPI %s timeout", ctx);
		return false;
	}

	q->QSPI_INTFLAG |= QSPI_INTFLAG_INSTREND_Msk;
	return true;
}

/*
 * Write command to QSPI register.
 *
 * This function writes a command to a QSPI register.
 *
 * Takes packet (pointer to the transfer packet containing cmd, address, data
 * buffer, number of bytes and callback mask), xfer (pointer to the transfer
 * descriptor with cmd/addr lengths, dummy lengths, async flag, direction),
 * and q (pointer to the QSPI register block).
 *
 * Returns true if the command was successfully issued (or queued for async);
 * false on error or timeout.
 */
static bool qspi_command_write(const struct mspi_xfer_packet *packet, const struct mspi_xfer *xfer,
			      qspi_registers_t *q)
{
	uint32_t mask = 0;
	bool async = xfer->async;

	/* Configure address */
	if (xfer->addr_length != 0) {
		q->QSPI_INSTRADDR = QSPI_INSTRADDR_ADDR(packet->address);

		mask |= QSPI_INSTRFRAME_ADDREN_Msk;
		if (xfer->addr_length == MCHP_HAL_MSPI_ADDR_3_BYTE) {
			mask |= QSPI_INSTRFRAME_ADDRLEN_24BITS;
		}
		/* addrlen = 4 */
		else {
			mask |= QSPI_INSTRFRAME_ADDRLEN_32BITS;
		}
	}

	/* Configure instruction */
	q->QSPI_INSTRCTRL = (QSPI_INSTRCTRL_INSTR((uint32_t)packet->cmd));

	/* Configure instruction frame */
	mask |= QSPI_INSTRFRAME_INSTREN_Msk;
	mask |= QSPI_INSTRFRAME_TFRTYPE(QSPI_INSTRFRAME_TFRTYPE_READ_Val);

	/* Preserve WIDTH and DDREN bits from current INSTRFRAME */
	mask |= (q->QSPI_INSTRFRAME & (QSPI_INSTRFRAME_WIDTH_Msk | QSPI_INSTRFRAME_DDREN_Msk));

	q->QSPI_INSTRFRAME = mask;

	if (async == false) {
		if (!qspi_wait_instrend(q, "command write")) {
			return false;
		}
	}

	return true;
}

/*
 * Read or write data to a QSPI register (no address phase).
 *
 * This function reads or writes data to a QSPI register.
 * The transfer direction is determined by packet->dir (MSPI_RX or MSPI_TX).
 *
 * Takes packet (pointer to the transfer packet containing cmd, address, data
 * buffer, number of bytes and callback mask), xfer (pointer to the transfer
 * descriptor with cmd/addr lengths, dummy lengths, async flag, direction),
 * and q (pointer to the QSPI registers).
 *
 * Returns true if the command was successfully issued (or queued for async);
 * false on error or timeout.
 */
static bool qspi_register_transfer(const struct mspi_xfer_packet *packet,
				   const struct mspi_xfer *xfer,
				   qspi_registers_t *q)
{
	uint32_t *qspi_buffer = (uint32_t *)QSPI_ADDR;
	uint32_t mask = 0;
	bool async = xfer->async;
	uint32_t tfrtype;

	/* Configure Instruction */
	q->QSPI_INSTRCTRL = QSPI_INSTRCTRL_INSTR((uint32_t)packet->cmd);

	/* Configure Instruction Frame */
	if (packet->dir == MSPI_RX) {
		mask |= QSPI_INSTRFRAME_DUMMYLEN((uint32_t)xfer->rx_dummy);
		tfrtype = QSPI_INSTRFRAME_TFRTYPE_READ_Val;
	} else {
		mask |= QSPI_INSTRFRAME_DUMMYLEN((uint32_t)xfer->tx_dummy);
		tfrtype = QSPI_INSTRFRAME_TFRTYPE_WRITE_Val;
	}

	mask |= QSPI_INSTRFRAME_INSTREN_Msk | QSPI_INSTRFRAME_DATAEN_Msk;
	mask |= QSPI_INSTRFRAME_TFRTYPE(tfrtype);

	/* Preserve WIDTH and DDREN bits from current INSTRFRAME */
	mask |= q->QSPI_INSTRFRAME & (QSPI_INSTRFRAME_WIDTH_Msk | QSPI_INSTRFRAME_DDREN_Msk);

	q->QSPI_INSTRFRAME = mask;

	/* Synchronize APB and AHB accesses */
	(void)(volatile uint32_t)q->QSPI_INSTRFRAME;

	if (packet->dir == MSPI_RX) {
		qspi_memcpy_8bit((uint8_t *)packet->data_buf,
				 (uint8_t *)qspi_buffer, packet->num_bytes);
	} else {
		qspi_memcpy_8bit((uint8_t *)qspi_buffer,
				 (uint8_t *)packet->data_buf, packet->num_bytes);
	}

	__DSB();

	qspi_end_transfer(q);

	/* not interrupt driven */
	if (async == false) {
		const char *ctx;

		if (packet->dir == MSPI_RX) {
			ctx = "register read";
		} else {
			ctx = "register write";
		}

		if (!qspi_wait_instrend(q, ctx)) {
			return false;
		}
	}

	return true;
}

/*
 * Read or write data to memory-mapped QSPI flash.
 *
 * This function reads or writes data to a memory-mapped QSPI flash device.
 * The transfer direction is determined by packet->dir (MSPI_RX or MSPI_TX).
 *
 * Takes packet (pointer to the transfer packet containing cmd, address, data
 * buffer, number of bytes and callback mask), xfer (pointer to the transfer
 * descriptor with cmd/addr lengths, dummy lengths, async flag, direction),
 * and q (pointer to the QSPI registers).
 *
 * Returns true if the command was successfully issued (or queued for async);
 * false on error or timeout.
 */
static bool qspi_memory_transfer(const struct mspi_xfer_packet *packet,
				 const struct mspi_xfer *xfer,
				 qspi_registers_t *q)
{
	uint32_t *qspi_mem = (uint32_t *)(QSPI_ADDR | packet->address);
	uint32_t *current_buffer_ptr = (uint32_t *)packet->data_buf;
	uint32_t length_32bit, length_8bit;

	bool status = false;
	bool async = xfer->async;
	uint32_t tfrtype;

	struct mchp_hal_mspi_pio_transfer trans = {0};

	/* "trans" containing "packet" and transfer descriptor "xfer" info */
	trans.device_instr = packet->cmd;
	trans.send_addr = (xfer->addr_length != 0);
	if (trans.send_addr) {
		trans.addrlen = xfer->addr_length;
		trans.device_addr = packet->address;
	}
	trans.direction = packet->dir;
	trans.rx_dummy = xfer->rx_dummy;
	trans.tx_dummy = xfer->tx_dummy;

	tfrtype = (packet->dir == MSPI_RX) ? QSPI_INSTRFRAME_TFRTYPE_READMEMORY_Val
					   : QSPI_INSTRFRAME_TFRTYPE_WRITEMEMORY_Val;

	if (qspi_setup_transfer(&trans, tfrtype, q)) {
		length_32bit = (packet->num_bytes) / 4UL;
		length_8bit = packet->num_bytes & 0x03U;

		/* Copy in 32-bit chunks for faster transfer */
		if (length_32bit > 0U) {
			if (packet->dir == MSPI_RX) {
				qspi_memcpy_32bit(current_buffer_ptr, qspi_mem, length_32bit);
			} else {
				qspi_memcpy_32bit(qspi_mem, current_buffer_ptr, length_32bit);
			}
		}
		current_buffer_ptr = current_buffer_ptr + length_32bit;
		qspi_mem = qspi_mem + length_32bit;

		/* left over buffer data copy in 8-bit chunks */
		if (length_8bit > 0U) {
			if (packet->dir == MSPI_RX) {
				qspi_memcpy_8bit((uint8_t *)current_buffer_ptr,
						 (uint8_t *)qspi_mem, length_8bit);
			} else {
				qspi_memcpy_8bit((uint8_t *)qspi_mem,
						 (uint8_t *)current_buffer_ptr, length_8bit);
			}
		}

		__DSB();

		qspi_end_transfer(q);

		/* not interrupt driven */
		if (async == false) {
			const char *ctx;

			if (packet->dir == MSPI_RX) {
				ctx = "memory read";
			} else {
				ctx = "memory write";
			}

			if (!qspi_wait_instrend(q, ctx)) {
				return false;
			}
		}

		status = true;
	}
	return status;
}

/*
 * Populate MSPI context for a transfer.
 *
 * Initializes the context with the transfer parameters. The controller
 * lock (ctx->lock) must already be held by the caller (acquired in
 * mspi_mchp_transceive()). It is released by mspi_mchp_transceive() on
 * sync completion and on the SPI/serial transfer failure paths, or by
 * mspi_context_release() from mspi_cleanup()/the timeout handler once an
 * async transfer completes.
 *
 * Returns 0 on success.
 */
static int mspi_context_populate(struct mspi_context *ctx,
				 const struct mspi_dev_id *dev_id,
				 const struct mspi_xfer *xfer,
				 mspi_callback_handler_t callback,
				 struct mspi_callback_context *callback_ctx)
{
	/* Initialize context for this transfer (lock already held by caller) */
	ctx->owner = dev_id;
	ctx->xfer = *xfer;
	ctx->packets_done = 0;
	ctx->callback = callback;
	ctx->callback_ctx = callback_ctx;

	return 0;
}

/* Serial memory mode frame type that carries a packet (qspi_serial_packet_op()) */
enum qspi_serial_op {
	QSPI_SERIAL_OP_CMD,	/* instruction (+ address), no data: qspi_command_write() */
	QSPI_SERIAL_OP_REG,	/* instruction + data, no address: qspi_register_transfer() */
	QSPI_SERIAL_OP_MEM,	/* instruction + address + data: qspi_memory_transfer() */
};

/*
 * Find the serial memory mode frame type for a packet. No register is touched.
 *
 * Used by mspi_serial_mode_execute_packet() and, for every packet of an async
 * transfer, by mspi_pio_serial_transceive() before packet 0 is queued.
 *
 * Takes controller (pointer to the MSPI device structure), packet (the packet to
 * check), xfer (the transfer descriptor with cmd/addr lengths), and op (set to the
 * frame type on success).
 *
 * Returns 0, or -EINVAL for a packet shape that no frame type carries, or (with
 * CONFIG_MSPI_MEMMAP) a memory read outside the mapped region.
 */
static int qspi_serial_packet_op(const struct device *controller,
				 const struct mspi_xfer_packet *packet,
				 const struct mspi_xfer *xfer, enum qspi_serial_op *op)
{
	/* Sanity checks */
	if (((xfer->cmd_length == 0) && (xfer->addr_length != 0)) ||
	    ((packet->num_bytes > 0) && (packet->data_buf == NULL))) {
		LOG_ERR("Invalid packet: addr without cmd, or num_bytes without data_buf");
		return -EINVAL;
	}

	if ((packet->dir == MSPI_TX) && (xfer->cmd_length != 0) && (packet->num_bytes == 0) &&
	    (packet->data_buf == NULL)) {
		/* Command write only - TX with instruction, with/without address, no data */
		*op = QSPI_SERIAL_OP_CMD;
	} else if ((packet->dir == MSPI_RX) && (xfer->cmd_length != 0) &&
		   (xfer->addr_length == 0) && (packet->num_bytes != 0) &&
		   (packet->data_buf != NULL)) {
		/* Register read - RX with instruction, no address, has data */
		*op = QSPI_SERIAL_OP_REG;
	} else if ((packet->dir == MSPI_TX) && (xfer->cmd_length != 0) &&
		   (xfer->addr_length == 0) && (packet->num_bytes != 0) &&
		   (packet->data_buf != NULL)) {
		/* Register write - TX with instruction, no address, has data */
		*op = QSPI_SERIAL_OP_REG;
	} else if ((packet->dir == MSPI_TX) && (xfer->cmd_length != 0) &&
		   (xfer->addr_length != 0) && (packet->num_bytes != 0) &&
		   (packet->data_buf != NULL)) {
		/* Memory write - TX with instruction, address, and data */
		*op = QSPI_SERIAL_OP_MEM;
	} else if ((packet->dir == MSPI_RX) && (xfer->cmd_length != 0) &&
		   (xfer->addr_length != 0) && (packet->num_bytes != 0) &&
		   (packet->data_buf != NULL)) {
#if defined(CONFIG_MSPI_MEMMAP)
		int ret = mspi_check_memory_bounds(controller->data, packet);

		if (ret != 0) {
			return ret;
		}
#endif
		/* Memory read - RX with instruction, address, and data */
		*op = QSPI_SERIAL_OP_MEM;
	} else {
		LOG_ERR("Unsupported packet configuration");
		return -EINVAL;
	}

	return 0;
}

/*
 * Perform a blocking MSPI transfer.
 *
 * This function handles a blocking transfer over the MSPI interface.
 *
 * Takes controller (pointer to the MSPI device structure), packet (pointer
 * to the transfer packet containing cmd, address, data buffer, number of
 * bytes and callback mask), and xfer (pointer to the transfer descriptor
 * with cmd/addr lengths, dummy lengths, async flag, direction).
 *
 * Returns 0 on success, negative error code on failure.
 */
static int mspi_serial_mode_execute_packet(const struct device *controller,
				  const struct mspi_xfer_packet *packet,
				  const struct mspi_xfer *xfer)
{
	const struct mspi_sam_qspi_cfg *cfg = controller->config;
	qspi_registers_t *q = cfg->reg_cfg.regs;
	enum qspi_serial_op op;
	bool ok;
	int ret;

	ret = qspi_serial_packet_op(controller, packet, xfer, &op);
	if (ret != 0) {
		return ret;
	}

	if (op == QSPI_SERIAL_OP_CMD) {
		ok = qspi_command_write(packet, xfer, q);
	} else if (op == QSPI_SERIAL_OP_REG) {
		ok = qspi_register_transfer(packet, xfer, q);
	} else {
		ok = qspi_memory_transfer(packet, xfer, q);
	}

	return ok ? 0 : -EIO;
}

/*
 * Perform a PIO-based MSPI transfer.
 *
 * This function handles a PIO-based transfer over the MSPI interface.
 *
 * Takes controller (pointer to the MSPI device structure), xfer (pointer to
 * the MSPI transfer structure), cb (callback function to be called upon
 * transfer completion), and cb_ctx (context to be passed to the callback
 * function).
 *
 * Returns 0 on success, negative error code on failure.
 */
static int mspi_pio_serial_transceive(const struct device *controller, const struct mspi_xfer *xfer,
				      mspi_callback_handler_t cb,
				      struct mspi_callback_context *cb_ctx)
{
	struct mspi_sam_qspi_data *data = controller->data;

	/* data->ctx(.callback, .callback_ctx) is initialized in init function with 0s(zeroes) &
	 * rest of fields are filled in mspi_context_populate and in else async part with
	 * "ctx->callback_ctx->mspi_evt"
	 */
	struct mspi_context *ctx = &data->ctx;
	const struct mspi_xfer_packet *packet;
	uint32_t packet_idx;
	int ret;

	/* Populate the context with transfer info. The controller lock is already
	 * held by the caller (mspi_mchp_transceive) and is released there for sync
	 * and failure paths, or by mspi_cleanup()/the timeout handler once an async
	 * transfer completes.
	 */
	mspi_context_populate(ctx, data->dev_id, xfer, cb, cb_ctx);

	if (ctx->xfer.async) {
		enum qspi_serial_op op;

		/* ASYNC: check every packet here, then queue packet 0 on the system work queue
		 * and return (mspi_async_begin() explains why packet 0 does not start here).
		 * Checking here lets a packet that cannot be sent return -EINVAL before any
		 * packet runs; on the work queue it would only show up as MSPI_BUS_ERROR.
		 */
		for (packet_idx = 0; packet_idx < ctx->xfer.num_packet; packet_idx++) {
			ret = qspi_serial_packet_op(controller, &ctx->xfer.packets[packet_idx],
						    &ctx->xfer, &op);
			if (ret != 0) {
				LOG_ERR("Async packet %u rejected: %d", packet_idx, ret);
				return ret;
			}
		}

		return mspi_async_begin(data);
	}

	/* SYNC: Loop through all packets using polling */
	while (ctx->packets_done < ctx->xfer.num_packet) {
		packet_idx = ctx->packets_done;
		packet = &ctx->xfer.packets[packet_idx];

		ret = mspi_serial_mode_execute_packet(controller, packet, xfer);

		ctx->packets_done++;
		if (ret != 0) {
			LOG_ERR("Serial transceive failed!");
			return -EIO;
		}
	}

	return ret;
}

/*
 * Perform a blocking SPI transceive using polling on the Microchip QSPI peripheral.
 *
 * Handles sending command/address/dummy bytes and reading/writing payload bytes by
 * polling QSPI status (RXC) and moving data between the peripheral and the packet buffer.
 *
 * Takes controller (pointer to the Zephyr device instance for the QSPI controller),
 * packet (pointer to the transfer packet containing cmd, address, data buffer,
 * number of bytes and callback mask), and xfer (pointer to the transfer descriptor
 * with cmd/addr lengths, dummy lengths, timeout, async flag).
 *
 * Returns 0 on success, negative errno on failure (e.g. -EIO, -EINVAL).
 */

static int spi_transceive_poll(const struct device *controller,
			       const struct mspi_xfer_packet *packet, const struct mspi_xfer *xfer)
{
	int ret;
	uint32_t timeout_us = 0;
	bool cmdwriteonly = false;

	uint16_t rx_clocks_remaining;
	uint16_t dummy_bytes;
	uint16_t dummy_bytes_tmp;
	uint8_t *tx_temp;
	uint8_t *rx_temp;

	uint32_t rx_drop;
	uint8_t address_len;
	uint8_t cmd_bytes_remaining;

	uint32_t received_data;
	uint32_t tx_packets_remaining = packet->num_bytes;
	uint32_t blocks;

	uint32_t tx_index;
	uint32_t rx_index;

	const struct mspi_sam_qspi_cfg *cfg = controller->config;
	qspi_registers_t *q = cfg->reg_cfg.regs;

	/* Validate data buffer for non-zero transfers */
	if ((packet->num_bytes > 0) && (packet->data_buf == NULL)) {
		LOG_ERR("NULL data buffer with num_bytes=%u", packet->num_bytes);
		return -EINVAL;
	}

	/* Validate: data transfer requires a command to initiate */
	if ((packet->num_bytes > 0) && (xfer->cmd_length == 0)) {
		LOG_ERR("Data transfer requires cmd_length > 0");
		return -EINVAL;
	}

	/* Validate: at minimum, a command must be provided */
	if (xfer->cmd_length == 0) {
		LOG_ERR("cmd_length must be > 0 for SPI transfer");
		return -EINVAL;
	}

	/* Calculate effective timeout */
	if (xfer->timeout > 0) {
		timeout_us = xfer->timeout * 1000;/* ms to us */
	} else {
		timeout_us = TIMEOUT_VALUE_US;
	}

	rx_clocks_remaining = packet->num_bytes;
	dummy_bytes = 0;
	dummy_bytes_tmp = 0;
	tx_temp = (uint8_t *)packet->data_buf;
	rx_temp = (uint8_t *)packet->data_buf;

	rx_drop = 0;
	address_len = xfer->addr_length;
	cmd_bytes_remaining = 0;

	tx_packets_remaining = packet->num_bytes;
	blocks = 0;

	tx_index = 0;
	rx_index = 0;

	if (packet->dir == MSPI_RX) {
		dummy_bytes = (xfer->rx_dummy + MSPI_BITS_ROUND_MASK) / BITS_PER_BYTE;
	} else {
		dummy_bytes = (xfer->tx_dummy + MSPI_BITS_ROUND_MASK) / BITS_PER_BYTE;
	}
	dummy_bytes_tmp = dummy_bytes;
	rx_drop = xfer->cmd_length + xfer->addr_length + dummy_bytes;

	/* Flush out any unread data in SPI read buffer */
	(void)q->QSPI_RXDATA;

	if (xfer->cmd_length != 0) {
		/* command write only, just break out of loop */
		if ((packet->dir == MSPI_TX) && (xfer->addr_length == 0) &&
		    (packet->num_bytes == 0) && (packet->data_buf == NULL)) {
			cmdwriteonly = true;
		}
		/* initiate the transfer - send first command byte (MSB for 2-byte cmds) */
		if (xfer->cmd_length == 2) {
			q->QSPI_TXDATA = (uint8_t)(packet->cmd >> QSPI_CMD_BYTE_SHIFT);
			cmd_bytes_remaining = 1;
		} else {
			q->QSPI_TXDATA = (uint8_t)packet->cmd;
		}
	}

	while (blocks <
	       (xfer->cmd_length + xfer->addr_length + packet->num_bytes + dummy_bytes)) {
		blocks++;

		ret = qspi_check_and_clear_error(q);
		if (ret != 0) {
			qspi_end_transfer(q);
			return ret;
		}
		if (!qspi_wait_intflag(q, QSPI_INTFLAG_RXC_Msk, timeout_us)) {
			LOG_ERR("Wait for received data to come in RXDATA from shifter timed out");
			qspi_end_transfer(q);
			return -ETIMEDOUT;
		}

		/* reading RXDATA clears RXC flag */
		received_data = ((q->QSPI_RXDATA & QSPI_RXDATA_DATA_Msk) >> QSPI_RXDATA_DATA_Pos);

		/* drop cmd,address,pre-dummy cycles */
		if (rx_drop != 0) {
			rx_drop--;
			if (cmdwriteonly) {
				qspi_end_transfer(q);
				break;
			}
		} else {
			if (packet->dir == MSPI_RX) {
				rx_temp[rx_index] = received_data;
				rx_index++;
				if (blocks == (xfer->cmd_length + xfer->addr_length +
					       packet->num_bytes + dummy_bytes)) {
					qspi_end_transfer(q);
					break;
				}
			}
			/* for MSPI_TX if addresses and data has been sent, end and exit */
			else if ((address_len == 0) && (tx_packets_remaining == 0)) {
				qspi_end_transfer(q);
				break;
			}
		}

		ret = qspi_check_and_clear_error(q);
		if (ret != 0) {
			qspi_end_transfer(q);
			return ret;
		}
		if (!qspi_wait_intflag(q, QSPI_INTFLAG_DRE_Msk, timeout_us)) {
			LOG_ERR("Wait for data to move from TXDATA to shifter timed out");
			qspi_end_transfer(q);
			return -ETIMEDOUT;
		}

		/* Check if this is the last block for TX transfers */
		if ((blocks == (xfer->cmd_length + xfer->addr_length + packet->num_bytes +
				dummy_bytes)) &&
		    (packet->dir == MSPI_TX)) {
			qspi_end_transfer(q);
			break;
		}

		if (cmd_bytes_remaining > 0) {
			/* Send remaining command byte(s) - low byte for 2-byte commands */
			q->QSPI_TXDATA = (uint8_t)packet->cmd;
			cmd_bytes_remaining--;
		} else if (address_len > 0) {
			q->QSPI_TXDATA = (uint8_t)(((packet->address &
						     (0x000000FF << (8 * (address_len - 1))))) >>
						   (8 * (address_len - 1)));
			address_len--;
		} else if (dummy_bytes_tmp > 0) {
			q->QSPI_TXDATA = QSPI_DUMMY_CYCLE_BYTE;
			dummy_bytes_tmp--;
		} else if ((rx_clocks_remaining > 0) && (packet->dir == MSPI_RX)) {
			/* Send dummy byte to clock in RX data */
			q->QSPI_TXDATA = QSPI_RX_CLOCK_BYTE;
			rx_clocks_remaining--;
		} else if (tx_packets_remaining > 0) {
			q->QSPI_TXDATA = tx_temp[tx_index];
			tx_index++;
			tx_packets_remaining--;
		} else {
			/* Safety: no more data to send, clock out dummy byte */
			q->QSPI_TXDATA = QSPI_RX_CLOCK_BYTE;
			LOG_WRN("Loop iteration with no data to send");
		}
	}

	/* Wait for transmit complete - ensures last byte fully shifted out */
	if (WAIT_FOR(((q->QSPI_INTFLAG & QSPI_INTFLAG_TXC_Msk) == QSPI_INTFLAG_TXC_Msk),
		      timeout_us, k_busy_wait(DELAY_US)) == 0) {
		LOG_ERR("TXC timeout - transfer may be incomplete");
		return -ETIMEDOUT;
	}

	/* Verify CS is deasserted after transfer */
	if (!WAIT_FOR(qspi_is_cs_deassert(q), QSPI_CS_RISE_WAIT_US, NULL)) {
		LOG_WRN("CS still asserted after transfer complete");
	}

	return ret;
}

/*
 * Perform an interrupt-driven SPI transceive on the Microchip QSPI peripheral.
 *
 * Initiates the SPI transceive process by sending the first byte out of TXDATA.
 * Then qspi_isr (interrupt handler) takes over handling the sending of
 * command/address/dummy bytes and reading/writing payload bytes and moving
 * data between the peripheral and the packet buffer.
 *
 * Takes controller (pointer to the Zephyr device instance for the QSPI controller),
 * packet (pointer to the transfer packet containing cmd, address, data buffer,
 * number of bytes and callback mask), and xfer (pointer to the transfer descriptor
 * with cmd/addr lengths, dummy lengths, timeout, async flag).
 *
 * Returns 0 on success, negative errno on failure (e.g. -EIO, -EINVAL).
 */

static int spi_transceive_async(const struct device *controller,
				const struct mspi_xfer_packet *packet, const struct mspi_xfer *xfer)
{
	int ret = 0;
	struct mchp_hal_spi_pio_transfer *qspi_obj;

	const struct mspi_sam_qspi_cfg *cfg = controller->config;
	struct mspi_sam_qspi_data *data = controller->data;
	qspi_registers_t *q = cfg->reg_cfg.regs;

	uint16_t dummy_bytes_tmp = 0;

	/* all fields of qspi_obj cleared/initialized in mspi_mchp_qspi_init function */
	memset(&data->qspi_obj, 0, sizeof(struct mchp_hal_spi_pio_transfer));
	qspi_obj = &data->qspi_obj;

	if (packet->dir == MSPI_RX) {
		qspi_obj->dummy_bytes =
			(xfer->rx_dummy + MSPI_BITS_ROUND_MASK) / BITS_PER_BYTE;
		qspi_obj->rx_buffer_bytes = packet->num_bytes;
	} else {
		qspi_obj->dummy_bytes =
			(xfer->tx_dummy + MSPI_BITS_ROUND_MASK) / BITS_PER_BYTE;
	}
	dummy_bytes_tmp = qspi_obj->dummy_bytes;
	qspi_obj->dummy_bytes_fix = qspi_obj->dummy_bytes;

	qspi_obj->rx_count = 0;
	qspi_obj->tx_count = 0;

	qspi_obj->transfer_is_busy = false;
	qspi_obj->addrlen = xfer->addr_length;

	if (packet->dir == MSPI_TX) {
		qspi_obj->rx_drop = xfer->cmd_length + xfer->addr_length + qspi_obj->dummy_bytes +
				   packet->num_bytes;
	} else {
		qspi_obj->rx_drop = xfer->cmd_length + xfer->addr_length + qspi_obj->dummy_bytes;
	}

	if (qspi_obj->transfer_is_busy == false) {
		/* Flush out any unread data in SPI read buffer */
		(void)q->QSPI_RXDATA;
		/* An overrun left over from the previous packet would fail this one in the ISR */
		q->QSPI_INTFLAG = QSPI_INTFLAG_ERROR_Msk;

		if (xfer->cmd_length != 0) {
			/* initiate the transfer with cmd/opcode */
			if (xfer->cmd_length == 2) {
				q->QSPI_TXDATA = (uint8_t)(
					(packet->cmd & 0xFF00) >> QSPI_CMD_BYTE_SHIFT);
				qspi_obj->cmd_bytes_remaining = xfer->cmd_length - 1;
			} else {
				q->QSPI_TXDATA = packet->cmd;
			}
			qspi_obj->blocks++;
		}

		/* Used less frequently */
		else if (xfer->addr_length != 0) {
			/* initiate the transfer with address */
			q->QSPI_TXDATA = (uint8_t)((packet->address &
						   (0x000000FF << (8 * (qspi_obj->addrlen - 1)))) >>
						   (8 * (qspi_obj->addrlen - 1)));
			qspi_obj->addrlen--;
			qspi_obj->blocks++;
		} else if (dummy_bytes_tmp > 0) {
			q->QSPI_TXDATA = QSPI_DUMMY_CYCLE_BYTE;
			dummy_bytes_tmp--;
			qspi_obj->dummy_bytes = dummy_bytes_tmp;
			qspi_obj->blocks++;
		} else if (qspi_obj->rx_buffer_bytes > 0) {
			/* send dummy byte to read data */
			q->QSPI_TXDATA = QSPI_RX_CLOCK_BYTE;
			qspi_obj->rx_buffer_bytes--;
			qspi_obj->blocks++;
		}
		/* initiate transfer directly with data */
		else if (packet->dir == MSPI_TX) {
			q->QSPI_TXDATA = packet->data_buf[qspi_obj->tx_count];
			qspi_obj->tx_count++;
			qspi_obj->blocks++;
		}
		/* Used less frequently */

		if (packet->dir == MSPI_RX) {
			/* enable RXC interrupt to get into qspi_isr */
			q->QSPI_INTENSET = QSPI_INTENSET_RXC_Msk |
					   QSPI_INTENSET_ERROR_Msk;
		} else if ((packet->dir == MSPI_TX) && (packet->num_bytes > 0)) {
			q->QSPI_INTENSET = QSPI_INTENSET_RXC_Msk |
					   QSPI_INTENSET_DRE_Msk |
					   QSPI_INTENSET_ERROR_Msk;
		} else if (packet->dir == MSPI_TX) {
			/* enable DRE interrupt to get into qspi_isr */
			q->QSPI_INTENSET = QSPI_INTENSET_DRE_Msk |
					   QSPI_INTENSET_ERROR_Msk;
		}
	} else {
		LOG_ERR("QSPI transfer is busy or invalid packet");
	}

	return ret;
}

/*
 * Start the next packet in the transfer sequence.
 *
 * Runs on the system work queue: packet 0 from mspi_async_start_work_handler(),
 * packets 1..N from mspi_async_packet_work_handler(). Arms the packet timer once
 * the packet has started.
 * Uses data->serial_mode_active to dispatch to the correct mode.
 * Uses ctx->packets_done as the current packet index.
 *
 * Returns 0 on success, negative errno on error.
 */
static int mspi_start_next_packet(const struct device *dev)
{
	struct mspi_sam_qspi_data *data = dev->data;
	const struct mspi_sam_qspi_cfg *cfg = dev->config;
	struct mspi_context *ctx = &data->ctx;
	qspi_registers_t *q = cfg->reg_cfg.regs;
	const struct mspi_xfer_packet *packet;
	uint32_t packet_idx;
	int ret;

	/* Get current packet */
	packet_idx = ctx->packets_done;
	if (packet_idx >= ctx->xfer.num_packet) {
		LOG_ERR("No more packets to process");
		return -EINVAL;
	}
	packet = &ctx->xfer.packets[packet_idx];

	/* Populate callback context for this packet (status = ~0 means in-progress) */
	if (ctx->callback_ctx != NULL) {
		ctx->callback_ctx->mspi_evt.evt_type = MSPI_BUS_XFER_COMPLETE;
		ctx->callback_ctx->mspi_evt.evt_data.controller = dev;
		ctx->callback_ctx->mspi_evt.evt_data.dev_id = ctx->owner;
		ctx->callback_ctx->mspi_evt.evt_data.packet = packet;
		ctx->callback_ctx->mspi_evt.evt_data.packet_idx = packet_idx;
		ctx->callback_ctx->mspi_evt.evt_data.status = ~0;
	}

	if (data->serial_mode_active) {
		/* Serial memory mode: enable INSTREND interrupt, start transfer */
		q->QSPI_INTENSET |= QSPI_INTENSET_INSTREND(1);
		ret = mspi_serial_mode_execute_packet(dev, packet, &ctx->xfer);
	} else {
		/* SPI mode: start async transfer (enables DRE/RXC/TXC interrupts) */
		ret = spi_transceive_async(dev, packet, &ctx->xfer);
	}

	if (ret != 0) {
		LOG_ERR("Failed to start packet %u: %d", packet_idx, ret);

		/* No frame was issued, so no ISR will clear the enables the start path may
		 * have set in INTENSET (INSTREND, or RXC/DRE/ERROR). Left on, they would
		 * fire during the next transfer.
		 */
		qspi_disable_all_interrupts(q);
		return ret;
	}

	/*
	 * Arm the packet timer now, after the start, so that it times the hardware:
	 *   serial: INTFLAG.INSTREND after CTRLA.LASTXFER (the CPU copy is already done);
	 *   SPI:    the ISR moving every byte, up to INTFLAG.TXC.
	 * Arming it after the start cannot miss an early completion. The ISR never touches
	 * the timer; it only queues the packet work, which stops the timer and runs on this
	 * same work queue thread after this handler returns. (mspi_dw.c arms before its
	 * start because its ISR stops the timer directly.)
	 *
	 * TIMEOUT BEHAVIOR: Each packet gets its own independent timeout.
	 * Example: If timeout=10ms and there are 5 packets:
	 *   - Packet 1 has 10ms to complete before timeout
	 *   - Packet 2 has 10ms to complete (timer restarts after packet 1)
	 *   - ... and so on for each packet
	 *   - Total transfer could take up to 50ms (5 packets x 10ms each)
	 *     without timing out, as long as no single packet exceeds 10ms.
	 *
	 * This is NOT a total transfer timeout. If you need a hard limit on
	 * total transfer time, implement it in the application layer.
	 */
	k_timer_start(&data->async_timer, K_MSEC(MSPI_EFFECTIVE_TIMEOUT(ctx->xfer.timeout)),
		      K_NO_WAIT);

	return 0;
}

/*
 * PIO-mode SPI transceive for the MSPI controller - process all packets in xfer
 * using SPI-mode PIO.
 *
 * Locks the MSPI context, iterates the packets in xfer and performs per-packet
 * transfers in SPI mode (either blocking polling or non-blocking/interrupt-driven),
 * and releases the context.
 *
 * Takes controller (pointer to the MSPI controller device), xfer (pointer to the
 * transfer descriptor containing packets, mode and timeout), cb (transfer-completion
 * callback, may be NULL if not used), and cb_ctx (context passed to cb, may be NULL).
 *
 * Returns 0 on success; negative errno on failure (e.g. -EINVAL, -EIO).
 */

static int mspi_pio_spi_transceive(const struct device *controller, const struct mspi_xfer *xfer,
				   mspi_callback_handler_t cb, struct mspi_callback_context *cb_ctx)
{
	struct mspi_sam_qspi_data *data = controller->data;

	int ret;

	struct mspi_context *ctx = &data->ctx;
	const struct mspi_xfer_packet *packet = NULL;
	uint32_t packet_idx;

	/* Populate the context with transfer info. The controller lock is already
	 * held by the caller (mspi_mchp_transceive) and is released there for sync
	 * and failure paths, or by mspi_cleanup()/the timeout handler once an async
	 * transfer completes.
	 */
	mspi_context_populate(ctx, data->dev_id, xfer, cb, cb_ctx);

	if (ctx->xfer.async) {
		/* ASYNC: queue packet 0 on the system work queue and return, like the serial
		 * engine. The SPI start (spi_transceive_async()) cannot fail, so there is
		 * nothing to check first.
		 */
		return mspi_async_begin(data);
	}

	/* SYNC: Loop through all packets using polling */
	while (ctx->packets_done < ctx->xfer.num_packet) {
		packet_idx = ctx->packets_done;
		packet = &ctx->xfer.packets[packet_idx];

		ret = spi_transceive_poll(controller, packet, xfer);

		ctx->packets_done++;
		if (ret != 0) {
			return ret;
		}
	}

	return ret;
}

static int mspi_validate_transceive_parameters(
	const struct device *controller,
	const struct mspi_dev_id *dev_id,
	const struct mspi_xfer *xfer,
	const struct mspi_sam_qspi_cfg **cfg_out,
	struct mspi_sam_qspi_data **data_out,
	qspi_registers_t **q_out)
{
	const struct mspi_sam_qspi_cfg *cfg;
	struct mspi_sam_qspi_data *data;
	qspi_registers_t *q;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	if ((dev_id == NULL) || (xfer == NULL)) {
		LOG_ERR("Invalid QSPI parameters");
		return -EINVAL;
	}

	cfg = controller->config;
	data = controller->data;
	q = cfg->reg_cfg.regs;

	if (q == NULL) {
		LOG_ERR("QSPI register pointer is NULL");
		return -EINVAL;
	}

	if (dev_id->dev_idx >= cfg->num_children) {
		LOG_ERR("%s:Device index is greater than number of children", __func__);
		return -EINVAL;
	}

	if (xfer->xfer_mode != MSPI_PIO) {
		LOG_ERR("Only MSPI_PIO transfer mode is supported");
		return -ENOTSUP;
	}

	if ((xfer->num_packet == 0U) || (xfer->packets == NULL) ||
	    (xfer->timeout > CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE)) {
		LOG_ERR("Invalid transfer: %u packets, timeout %u ms", xfer->num_packet,
			xfer->timeout);
		return -EFAULT;
	}

	/* A 3-byte address carries 24 bits. SPI mode and the serial frames send only the
	 * low 3 bytes, so a higher address would reach the wrong flash address. Reject it.
	 */
	if (xfer->addr_length == MCHP_HAL_MSPI_ADDR_3_BYTE) {
		for (uint32_t i = 0U; i < xfer->num_packet; i++) {
			if (xfer->packets[i].address > QSPI_ADDR_3_BYTE_MAX) {
				LOG_ERR("Packet %u address 0x%08x does not fit 3-byte addressing",
					i, xfer->packets[i].address);
				return -EINVAL;
			}
		}
	}

	*cfg_out = cfg;
	*data_out = data;
	*q_out = q;

	return 0;
}

/*
 * Put a child on the bus and assert its GPIO chip select (transfer path).
 *
 * qspi_activate_device() makes the controller hold this child's BAUD, CTRLB
 * and INSTRFRAME (DDREN/ADDRLEN/WIDTH) settings: its saved copy, or its
 * devicetree settings the first time. It also makes the child the active
 * device. Then the child's CE GPIO is asserted (software multi-peripheral
 * mode only; with the hardware CS this does nothing). No data is transferred.
 *
 * Takes controller (MSPI controller device) and dev_id (target child,
 * dev_idx already checked to be below num_children).
 *
 * Returns 0 on success, negative error code on failure.
 */
static int mspi_switch_to_device(const struct device *controller, const struct mspi_dev_id *dev_id)
{
	int ret;

	ret = qspi_activate_device(controller, dev_id->dev_idx);
	if (ret != 0) {
		LOG_ERR("Failed to activate device %d: %d", dev_id->dev_idx, ret);
		return ret;
	}

	ret = gpio_cs_assert(controller, dev_id->dev_idx);
	if (ret != 0) {
		LOG_ERR("Failed to assert CS for device %d: %d", dev_id->dev_idx, ret);
	}

	return ret;
}

/*
 * Transceive data over MSPI.
 *
 * Picks the engine for the whole transfer with qspi_select_engine() before any
 * register is touched, puts the child on the bus, and runs the transfer in
 * that engine. If it is not the engine the child rests in,
 * restore_resting_mode is set before the transfer starts, so that the end of
 * the transfer writes CTRLB.MODE/CSMODE back (qspi_restore_resting_mode()).
 *
 * A sync transfer, and an async one rejected before it is queued, finish here:
 * restore the engine, deassert CS, give ctx.lock. An async transfer that is
 * queued (mspi_async_begin()) returns 0 at once with ctx.lock still held, and
 * mspi_cleanup() or the timeout handler finishes it on the work queue. A packet
 * that then fails to start is reported as MSPI_BUS_ERROR.
 *
 * Takes controller (pointer to the MSPI device structure), dev_id (pointer to
 * the MSPI device ID structure), and xfer (pointer to the MSPI transfer
 * structure).
 *
 * Returns 0 on success, or a negative error code:
 *   -EINVAL   bad argument, a 3-byte address above 0xFFFFFF, an async transfer with
 *             no MSPI_BUS_XFER_COMPLETE callback registered, or CTRLB.DATALEN is not
 *             8 bits for an SPI mode transfer;
 *   -ENOTSUP  xfer_mode is not MSPI_PIO, or no engine can carry the transfer
 *             (the hardware is not touched in that case);
 *   -EFAULT   no packets, NULL packets, or a timeout above the tolerance;
 *   -EIO      QSPI disabled or CS not deasserted, or the transfer failed.
 * An async transfer can also return the negative k_work_submit() error if the
 * system work queue refuses the start.
 */
static int mspi_mchp_transceive(const struct device *controller, const struct mspi_dev_id *dev_id,
				const struct mspi_xfer *xfer)
{
	const struct mspi_sam_qspi_cfg *cfg;
	struct mspi_sam_qspi_data *data;
	struct mspi_mchp_cached_hw_cfg *st;

	mspi_callback_handler_t cb;
	struct mspi_callback_context *cb_ctx;
	qspi_registers_t *q;

	bool serial;
	int ret;

	ret = mspi_validate_transceive_parameters(controller, dev_id, xfer, &cfg, &data, &q);
	if (ret < 0) {
		LOG_ERR("mspi_validate_transceive_parameters failed");
		return ret;
	}

	/* Acquire the controller lock before switching devices. This protects
	 * active_dev_idx, the CS lines and the shared QSPI registers for the whole
	 * switch + transfer sequence. Once an async transfer is queued
	 * (mspi_async_begin()), the lock stays held and is released by
	 * mspi_cleanup()/the timeout handler; every other path releases it
	 * explicitly below.
	 */
	k_sem_take(&data->ctx.lock, K_FOREVER);

	/* Read the callback pair only now: mspi_mchp_register_callback() writes it with
	 * ctx.lock held, so it cannot change until this transfer gives the lock.
	 */
	cb = data->cbs[dev_id->dev_idx][MSPI_BUS_XFER_COMPLETE];
	cb_ctx = data->cb_ctxs[dev_id->dev_idx][MSPI_BUS_XFER_COMPLETE];
	if (xfer->async && ((cb == NULL) || (cb_ctx == NULL))) {
		LOG_ERR("%s: Callback handler or context is NULL for async mode", __func__);
		k_sem_give(&data->ctx.lock);
		return -EINVAL;
	}

	/* Choose the engine first: -ENOTSUP leaves the bus, CS and registers untouched */
	st = &data->hw_cache[dev_id->dev_idx];
	ret = qspi_select_engine(st, xfer, &serial);
	if (ret != 0) {
		k_sem_give(&data->ctx.lock);
		return ret;
	}

	/* Switch to current device */
	ret = mspi_switch_to_device(controller, dev_id);
	if (ret < 0) {
		LOG_ERR("Failed to switch to current device");
		k_sem_give(&data->ctx.lock);
		return ret;
	}

	/* Owner of this transfer: mspi_context_populate() copies it into ctx.owner,
	 * and the async callback reports it as mspi_evt.evt_data.dev_id.
	 */
	data->dev_id = dev_id;

	/* CS can still be rising after the previous transfer. Read CSSTATUS once before the
	 * timed wait, which is slow to start.
	 */
	if (((q->QSPI_STATUS & QSPI_STATUS_ENABLE_Msk) == 0) ||
	    (!qspi_is_cs_deassert(q) &&
	     !WAIT_FOR(qspi_is_cs_deassert(q), QSPI_CS_RISE_WAIT_US, NULL))) {
		LOG_ERR("QSPI module not enabled or CS line not de-asserted");
		gpio_cs_deassert(controller, data->active_dev_idx);
		k_sem_give(&data->ctx.lock);
		return -EIO;
	}

	/* Clear all interrupt flags only now: a frame that ends during the CS wait sets
	 * INSTREND, and the next serial transfer would take it as its own end.
	 */
	qspi_clear_all_interrupts(q);

	/* SPI mode moves the number of bits in CTRLB.DATALEN per transfer, and the
	 * SPI paths move whole bytes, so DATALEN must be 8BITS (0). Checked here, for
	 * sync and async, before the engine is switched.
	 */
	if (!serial && ((q->QSPI_CTRLB & QSPI_CTRLB_DATALEN_Msk) != QSPI_CTRLB_DATALEN_8BITS)) {
		LOG_ERR("DATALEN not configured for 8-bit transfers");
		gpio_cs_deassert(controller, data->active_dev_idx);
		k_sem_give(&data->ctx.lock);
		return -EINVAL;
	}

	/* Set before the start: once packet 0 is queued, the work queue can start and
	 * finish the transfer and run mspi_cleanup() before mspi_mchp_transceive() returns.
	 * Set after the start, that cleanup would not see the flag and CTRLB.MODE
	 * would stay on the wrong engine.
	 */
	if (serial != qspi_dev_resting_serial(st)) {
		data->restore_resting_mode = true;
	}

	/* Write CTRLB.MODE/CSMODE for this transfer. When the engine is the resting one
	 * this rewrites the same value (it also repairs a stale MODE).
	 */
	qspi_set_engine(q, serial);
	data->serial_mode_active = serial;

	if (serial) {
		ret = mspi_pio_serial_transceive(controller, xfer, cb, cb_ctx);
	} else {
		ret = mspi_pio_spi_transceive(controller, xfer, cb, cb_ctx);
	}

	if ((xfer->async == false) || (ret != 0)) {
		if (ret != 0) {
			LOG_ERR("%s transceive failed: %d", serial ? "serial" : "SPI", ret);
		}

		qspi_restore_resting_mode(controller);
		gpio_cs_deassert(controller, data->active_dev_idx);
		k_sem_give(&data->ctx.lock);
	}

	/* ASYNC success: ctx.lock stays held; mspi_cleanup()/the timeout handler release it */
	return ret;
}

static bool mspi_is_transfer_in_progress(struct k_sem *lock)
{
	return (k_sem_count_get(lock) == 0);
}

/*
 * Get the status of MSPI channel.
 *
 * This function returns the current operational status of the specified MSPI
 * channel, indicating whether a transfer is in progress. On SAM D5x/E5x, this
 * checks both the driver's transfer state and hardware chip select status.
 *
 * Takes controller (pointer to the MSPI device structure) and ch (channel number,
 * unused as SAM D5x/E5x has single QSPI controller).
 *
 * Returns 0 if channel is idle, 1 if busy, negative error code on failure.
 */
static int mspi_mchp_get_channel_status(const struct device *controller, uint8_t ch)
{
	ARG_UNUSED(ch);

	const struct mspi_sam_qspi_cfg *config;
	struct mspi_sam_qspi_data *data;
	qspi_registers_t *q;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	config = controller->config;
	data = controller->data;
	q = config->reg_cfg.regs;

	if (q == NULL) {
		LOG_ERR("%s: QSPI register pointer is NULL", __func__);
		return -EINVAL;
	}

	/* Check if a SPI mode or serial mode transfer is in progress */
	if (mspi_is_transfer_in_progress(&data->ctx.lock)) {
		LOG_ERR("%s: A transfer is in progress", __func__);
		return -EBUSY;
	}

	/* Check CSSTATUS in STATUS register */
	if ((q->QSPI_STATUS & QSPI_STATUS_CSSTATUS_Msk) == 0) {
		LOG_ERR("%s: CS is asserted", __func__);
		return -EBUSY;
	}

	/* Channel is ready */
	return 0;
}

#if defined(CONFIG_MSPI_SCRAMBLE)
/*
 * Configure QSPI scrambling.
 *
 * Enables or disables hardware scrambling for memory transfers. The scramble
 * key comes from devicetree (scramble-key property). Scrambling applies only
 * to READMEMORY/WRITEMEMORY transfers (serial memory mode), not regular SPI.
 *
 * Takes controller (MSPI controller device), dev_id (must be the active
 * child) and cfg (scramble settings).
 *
 * Waits up to CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE ms for a running
 * transfer to release the bus (ctx.lock).
 *
 * Returns 0 on success, -EINVAL for bad arguments or a missing scramble-key,
 * -ESTALE if dev_id is not the active child, or -EBUSY if a transfer still
 * holds the bus after that time.
 */
static int mspi_mchp_scramble_config(const struct device *controller,
				     const struct mspi_dev_id *dev_id,
				     const struct mspi_scramble_cfg *cfg)
{
	const struct mspi_sam_qspi_cfg *config;
	struct mspi_sam_qspi_data *data;
	qspi_registers_t *q;
	uint32_t ctrl;
	int ret;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	if ((dev_id == NULL) || (cfg == NULL)) {
		LOG_ERR("NULL device ID or scramble config");
		return -EINVAL;
	}

	config = controller->config;
	data = controller->data;
	q = config->reg_cfg.regs;

	/* Require scramble-key in DT if enabling */
	if ((cfg->enable) && (config->scramble_key == 0)) {
		LOG_ERR("%s: scramble-key not set in devicetree", __func__);
		return -EINVAL;
	}

	/*
	 * Wait for a running transfer: memory transfers use QSPI_SCRAMBKEY and
	 * QSPI_SCRAMBCTRL, and active_dev_idx changes only under ctx.lock.
	 * Holding ctx.lock means no transfer can start with a half-written key.
	 *
	 * No need to disable QSPI - datasheet section 37.6.9 says:
	 * "The scrambling and unscrambling are performed on-the-fly without
	 * impacting the throughput."
	 */
	if (k_sem_take(&data->ctx.lock, QSPI_CFG_LOCK_TIMEOUT) != 0) {
		LOG_ERR("%s: Bus busy", __func__);
		return -EBUSY;
	}

	ret = 0;
	if (dev_id->dev_idx != data->active_dev_idx) {
		LOG_ERR("%s: dev_id mismatch", __func__);
		ret = -ESTALE;
	} else if (cfg->enable) {
		/* Key first, so SCRAMBCTRL.ENABLE never runs with an old key */
		q->QSPI_SCRAMBKEY = config->scramble_key;

		/* Enable scrambling, optionally disable random value */
		ctrl = QSPI_SCRAMBCTRL_ENABLE_Msk;
		if (config->scramble_random_disable) {
			ctrl |= QSPI_SCRAMBCTRL_RANDOMDIS_Msk;
		}
		q->QSPI_SCRAMBCTRL = ctrl;

		data->scramble_cfg = *cfg;
		LOG_DBG("Scramble enabled, random value %s",
			config->scramble_random_disable ? "disabled" : "enabled");
	} else {
		q->QSPI_SCRAMBCTRL = 0;

		data->scramble_cfg = *cfg;
		LOG_DBG("Scramble disabled");
	}

	k_sem_give(&data->ctx.lock);

	return ret;
}
#endif /* CONFIG_MSPI_SCRAMBLE */

#if defined(CONFIG_MSPI_MEMMAP)
/*
 * Enable or disable memory-mapped access for one child.
 *
 * Only records the request in xip_enabled and memmap_cfg[dev_idx]; no
 * register is written. mspi_check_memory_bounds() reads the record during
 * this child's own transfers, when it is the active device, so the child does
 * not have to be the active device here.
 *
 * Memory-mapped access goes through the QSPI memory space, which is the
 * serial memory mode data path (CTRLB.MODE = 1, datasheet 37.6.8.2), and
 * serial memory mode supports only CPP mode 0 (37.6.5). So enabling is
 * allowed only for a child whose configured CPP is mode 0, checked on the
 * stored setting, never on CTRLB.MODE. Disabling is always allowed.
 *
 * Takes controller (MSPI controller device), dev_id (target child) and cfg
 * (memory map settings).
 *
 * Returns 0 on success, -EINVAL for bad arguments, -ENOTSUP when enabling for
 * a child that is not CPP mode 0, or -EBUSY if a transfer still holds the bus
 * (ctx.lock) after CONFIG_MSPI_COMPLETION_TIMEOUT_TOLERANCE ms.
 */
static int mspi_mchp_memmap_config(const struct device *controller,
				   const struct mspi_dev_id *dev_id,
				   const struct mspi_memmap_cfg *cfg)
{
	const struct mspi_sam_qspi_cfg *config;
	struct mspi_sam_qspi_data *data;
	uint16_t dev_idx;
	const char *str;
	int ret;

	if (qspi_validate_controller(controller) != 0) {
		return -EINVAL;
	}

	if ((dev_id == NULL) || (cfg == NULL)) {
		LOG_ERR("NULL device ID or memory map config");
		return -EINVAL;
	}

	config = controller->config;
	data = controller->data;
	dev_idx = dev_id->dev_idx;

	if (dev_idx >= config->num_children) {
		LOG_ERR("%s: Device index %u out of range", __func__, dev_idx);
		return -EINVAL;
	}

	/* Wait for a running transfer: mspi_check_memory_bounds() reads xip_enabled
	 * and memmap_cfg[] during transfers, and the CPP check reads hw_cache[],
	 * which dev_config rewrites under ctx.lock
	 */
	if (k_sem_take(&data->ctx.lock, QSPI_CFG_LOCK_TIMEOUT) != 0) {
		LOG_ERR("%s: Bus busy", __func__);
		return -EBUSY;
	}

	ret = 0;
	if (cfg->enable == false) {
		/* Disabling always works, even if the child's CPP mode changed since */
		data->xip_enabled &= ~BIT(dev_idx);
		memset(&data->memmap_cfg[dev_idx], 0, sizeof(struct mspi_memmap_cfg));
	} else if (qspi_dev_resting_serial(&data->hw_cache[dev_idx]) == false) {
		/* Only enabling needs serial memory mode (CPP mode 0, datasheet 37.6.5) */
		LOG_ERR("%s: Device %u is not CPP mode 0 (no serial memory mode)", __func__,
			dev_idx);
		ret = -ENOTSUP;
	} else {
		data->xip_enabled |= BIT(dev_idx);
		data->memmap_cfg[dev_idx] = *cfg;
		if (cfg->permission == MSPI_MEMMAP_READ_WRITE) {
			str = "READ_WRITE";
		} else {
			str = "READ_ONLY";
		}
		LOG_DBG("XIP enabled for device %d, address offset = 0x%08x, "
			"size = 0x%08x, permission = %s",
			dev_idx, cfg->address_offset, cfg->size, str);
	}

	k_sem_give(&data->ctx.lock);

	return ret;
}
#endif

/* Driver API table */
static DEVICE_API(mspi, mspi_sam_qspi_api) = {
	.config = mspi_mchp_config,
	.dev_config = mspi_mchp_dev_config,
	.transceive = mspi_mchp_transceive,
	.register_callback = mspi_mchp_register_callback,
	.timing_config = mspi_mchp_timing_config,
	.get_channel_status = mspi_mchp_get_channel_status,
#if defined(CONFIG_MSPI_SCRAMBLE)
	.scramble_config = mspi_mchp_scramble_config,
#endif
#if defined(CONFIG_MSPI_MEMMAP)
	.memmap_config = mspi_mchp_memmap_config,
#endif
};

/*
 * Initialize QSPI module.
 *
 * Takes controller (pointer to the MSPI device structure).
 *
 * Returns 0 on success, negative error code on failure.
 */
static int mspi_mchp_qspi_init(const struct device *controller)
{
	struct mspi_sam_qspi_data *data;
	const struct mspi_sam_qspi_cfg *cfg;
	const struct mspi_child_cfg *child_cfg_ptr;

	int ret;

	if (qspi_validate_controller(controller) != 0) {
		LOG_ERR("Invalid QSPI controller parameters");
		return -EINVAL;
	}

	data = controller->data;
	cfg = controller->config;
	child_cfg_ptr = cfg->child_cfg;

	if ((child_cfg_ptr == NULL) || (cfg->num_children == 0)) {
		LOG_ERR("No children or invalid child configuration");
		return -EINVAL;
	}

	/* Check the child reg values and seed each child's saved state from devicetree */
	ret = qspi_reset_dev_state(controller);
	if (ret != 0) {
		return ret;
	}

	#if defined(CONFIG_MSPI_MEMMAP)
	data->xip_enabled = 0;
	#endif

	/* One-time runtime object initialization */
	k_sem_init(&data->ctx.lock, 1, 1);

	memset(&data->qspi_obj, 0, sizeof(struct mchp_hal_spi_pio_transfer));

	/* Note: cbs and cb_ctxs arrays are static and zero-initialized */

	data->ctx.owner = NULL;

	/* init the data->ctx.xfer values */
	data->ctx.xfer.async = false;
	data->ctx.xfer.xfer_mode = MSPI_PIO;
	data->ctx.xfer.tx_dummy = 0;
	data->ctx.xfer.rx_dummy = 0;
	data->ctx.xfer.cmd_length = 0;
	data->ctx.xfer.addr_length = 0;
	data->ctx.xfer.priority = 0;
	data->ctx.xfer.packets = NULL;
	data->ctx.xfer.num_packet = 0;

	data->ctx.packets_done = 0;

	data->ctx.callback = NULL;
	data->ctx.callback_ctx = NULL;

	data->ctx.asynchronous = false;

	data->is_last_byte_xfer_in_progress = false;

	/* Initialize async infrastructure */
	data->dev = controller;
	k_sem_init(&data->async_sync_sem, 0, 1);
	k_timer_init(&data->async_timer, mspi_async_timeout_timer_handler, NULL);
	/* The start, packet and timeout work all run on the system work queue, one at a
	 * time. The async design relies on this: the timeout work can never run while a
	 * packet is being started, and the k_work_cancel() calls only drop work queued
	 * behind the running handler.
	 */
	k_work_init(&data->async_start_work, mspi_async_start_work_handler);
	k_work_init(&data->async_timeout_work, mspi_async_timeout_work_handler);
	k_work_init(&data->async_packet_work, mspi_async_packet_work_handler);
	data->serial_mode_active = false;
	data->async_result = 0;
	data->async_packet_complete = false;
	data->async_timed_out = false;

	/* Hardware-only initialization. No lock: init runs once at boot, before
	 * any other call into this driver.
	 */
	ret = qspi_hw_init(controller);
	if (ret != 0) {
		LOG_ERR("QSPI hardware init failed");
		return ret;
	}

	/* iterate over all children and configure each child device */
	ret = mspi_apply_child_configs(controller);
	if (ret != 0) {
		LOG_ERR("Failed to initialize child hardware");
		return ret;
	}

	/* The flash needs time after power-up before its first command (SST26VF064B:
	 * TPU-READ and TPU-WRITE, 100 us). Wait once here, not before every transfer.
	 */
	k_busy_wait(QSPI_POWERUP_WAIT_US);

	return ret;
}

/*
 * One entry per enabled child under this controller instance. .cs and
 * MSPI_MCHP_CHILD_CFG's .id.dev_idx both come from the child's reg, which
 * mspi_find_child_pos() relies on to map a dev_idx to the child's position.
 */
#define CHILD_DESC(child)                                                                          \
	{                                                                                          \
		.cs = DT_REG_ADDR(child),                                                          \
	}

/*
 * Build child config (id + cfg)
 */
#define MSPI_MCHP_CHILD_CFG(node)                                                                  \
	{                                                                                          \
		.id =                                                                              \
			{                                                                          \
				.dev_idx = DT_REG_ADDR(node),                              \
			},                                                                         \
		.cfg = {.freq = DT_PROP_OR(node, mspi_max_frequency, 0),                           \
			.io_mode = DT_ENUM_IDX_OR(node, mspi_io_mode, 0),                          \
			.data_rate = DT_ENUM_IDX_OR(node, mspi_data_rate, 0),                      \
			.cpp = DT_ENUM_IDX_OR(node, mspi_cpp_mode, 0),                             \
			.ce_polarity = DT_ENUM_IDX_OR(node, mspi_ce_polarity, 0),                  \
			.dqs_enable = false,                                                       \
			.cmd_length = DT_ENUM_IDX_OR(node, command_length, 1),                     \
			.addr_length = DT_ENUM_IDX_OR(node, address_length, 3),                    \
			.read_cmd = DT_PROP_OR(node, read_command, 0x0B),                          \
			.write_cmd = DT_PROP_OR(node, write_command, 0x02),                        \
			.rx_dummy = DT_PROP_OR(node, rx_dummy, 8),                                 \
			.tx_dummy = DT_PROP_OR(node, tx_dummy, 0),                                 \
			.mem_boundary = COND_CODE_1(DT_NODE_HAS_PROP(node, ce_break_config),       \
					(DT_PROP_BY_IDX(node, ce_break_config, 0)), (0)),          \
			.time_to_break = COND_CODE_1(DT_NODE_HAS_PROP(node, ce_break_config),      \
					(DT_PROP_BY_IDX(node, ce_break_config, 1)), (0)),          \
		},                                                                                 \
		.dlybs = DT_PROP_OR(node, dlybs, 0),                                               \
		.dlycs = DT_PROP_OR(node, dlycs, 0),                                               \
		.dlybct = DT_PROP_OR(node, dlybct, 0),                                             \
	}

/*
 * Controller instantiation from DT (is meant for mspi_config() if user doesn't
 * call mspi_config())
 */
#define MSPI_MCHP_CONFIG(inst)                                                                     \
	{                                                                                          \
		.channel_num = 0,                                                                  \
		.op_mode = DT_ENUM_IDX_OR(DT_DRV_INST(inst), op_mode, MSPI_OP_MODE_CONTROLLER),    \
		.duplex = DT_ENUM_IDX_OR(DT_DRV_INST(inst), duplex, MSPI_HALF_DUPLEX),             \
		.max_freq = DT_INST_PROP_OR(                                                       \
			inst, clock_frequency,                                                     \
			120000000), /* 120Mhz for CLK_QSPI_AHB not CLK_QSPI_AHB2X */               \
		.dqs_support = DT_INST_PROP_OR(inst, dqs_support, false),                          \
		.num_periph = DT_INST_CHILD_NUM(inst),                                             \
		.sw_multi_periph = DT_INST_PROP(inst, software_multiperipheral),                   \
	}

/*
 * Generate child configuration arrays per controller instance
 */
#define MSPI_MCHP_GEN_CHILD_TABLES(inst)                                                           \
	static const struct mspi_child_desc mspi_child_desc_##inst[] = {                           \
		DT_FOREACH_CHILD_STATUS_OKAY(DT_DRV_INST(inst), CHILD_DESC)};                      \
	static const struct mspi_child_cfg mspi_child_cfg_##inst[] = {                             \
		DT_FOREACH_CHILD_STATUS_OKAY(DT_DRV_INST(inst), MSPI_MCHP_CHILD_CFG)};

/*
 * Macro to configure and enable MSPI IRQ
 */
#define MCHP_MSPI_IRQ_CONNECT(inst, m)                                                             \
	do {                                                                                       \
		IRQ_CONNECT(DT_INST_IRQ_BY_IDX(inst, m, irq),                                      \
			    DT_INST_IRQ_BY_IDX(inst, m, priority), qspi_isr,                  \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQ_BY_IDX(inst, m, irq));                                      \
	} while (false)

/*
 * Configure MSPI interrupts for instance inst.
 *
 * This function sets up the interrupt handlers for the MSPI instance
 * specified by inst.
 */
#define MSPI_MCHP_IRQ_HANDLER(inst)                                                                \
	static void mspi_mchp_irq_config_##inst(const struct device *dev)                          \
	{                                                                                          \
		MCHP_MSPI_IRQ_CONNECT(inst, 0);                                                    \
	}

/*
 * Macro to declare an IRQ handler function
 */
#define MSPI_MCHP_IRQ_HANDLER_DECL(inst)                                                           \
	static void mspi_mchp_irq_config_##inst(const struct device *dev)
#define MSPI_MCHP_IRQ_HANDLER_FUNC(inst) .irq_config_func = mspi_mchp_irq_config_##inst,

/*
 * Macro that declares and initializes a Microchip MSPI device instance:
 * allocates/initializes driver data, configures hardware resources and
 * registers the device with the OS.
 */
#define MSPI_MCHP_DEVICE_INIT(inst)                                                                \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
	MSPI_MCHP_IRQ_HANDLER_DECL(inst);                                                          \
	static struct mspi_mchp_cached_hw_cfg hw_cache_##inst[DT_INST_CHILD_NUM(inst)];           \
	static mspi_callback_handler_t cbs_##inst[DT_INST_CHILD_NUM(inst)][MSPI_BUS_EVENT_MAX];    \
	static struct mspi_callback_context *cb_ctxs_##inst                                        \
		[DT_INST_CHILD_NUM(inst)][MSPI_BUS_EVENT_MAX];                                     \
	IF_ENABLED(CONFIG_MSPI_MEMMAP,                                                             \
		(static struct mspi_memmap_cfg memmap_cfg_##inst[DT_INST_CHILD_NUM(inst)];))       \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, ce_gpios),                                          \
		(static const struct gpio_dt_spec ce_gpios_##inst[] = {                            \
			DT_INST_FOREACH_PROP_ELEM_SEP(inst, ce_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))\
		};))                                                                               \
	static struct mspi_sam_qspi_data mspi_sam_qspi_data_##inst = {                             \
		.dev_id = NULL,                                                                    \
		.qspi_obj = {0},                                                                   \
		.active_dev_idx = 0,                                                               \
		.hw_cache = hw_cache_##inst,                                                       \
		.cbs = cbs_##inst,                                                                 \
		.cb_ctxs = cb_ctxs_##inst,                                                         \
		IF_ENABLED(CONFIG_MSPI_MEMMAP, (.memmap_cfg = memmap_cfg_##inst,))                 \
	};                                                                                         \
	static const struct mspi_sam_qspi_cfg mspi_sam_qspi_cfg_##inst = {                         \
		.reg_cfg = {.regs = (qspi_registers_t *)DT_INST_REG_ADDR(inst), .pads = 0},        \
		.reg_size = DT_INST_REG_SIZE(inst),                                                \
		.mspicfg = MSPI_MCHP_CONFIG(inst),                                                 \
		.mspicfg.re_init = false,                                                          \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		MSPI_MCHP_IRQ_HANDLER_FUNC(inst).mspi_clock =                                      \
			{                                                                          \
				.mclk_apb = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(   \
					inst, apb, subsystem),                                     \
				.mclk_ahb = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(   \
					inst, ahb, subsystem),                                     \
				.mclk_ahb2x = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME( \
					inst, ahb2x, subsystem),                                   \
			},                                                                         \
		.child_desc = mspi_child_desc_##inst,                                              \
		.num_children = ARRAY_SIZE(mspi_child_desc_##inst),                                \
		.child_cfg = mspi_child_cfg_##inst,                                                \
		IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, ce_gpios),                                  \
			(.ce_gpios = ce_gpios_##inst,                                              \
			 .ce_gpios_len = ARRAY_SIZE(ce_gpios_##inst),))                            \
		.sw_multi_periph = DT_INST_PROP(inst, software_multiperipheral),                   \
		IF_ENABLED(CONFIG_MSPI_SCRAMBLE,                                                   \
			(.scramble_key = DT_INST_PROP_OR(inst, scramble_key, 0),                   \
			 .scramble_random_disable = DT_INST_PROP(inst, scramble_random_disable),)) \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, mspi_mchp_qspi_init, NULL, &mspi_sam_qspi_data_##inst,         \
			      &mspi_sam_qspi_cfg_##inst, POST_KERNEL,                              \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &mspi_sam_qspi_api);             \
	MSPI_MCHP_IRQ_HANDLER(inst)

DT_INST_FOREACH_STATUS_OKAY(MSPI_MCHP_GEN_CHILD_TABLES)
DT_INST_FOREACH_STATUS_OKAY(MSPI_MCHP_DEVICE_INIT)
