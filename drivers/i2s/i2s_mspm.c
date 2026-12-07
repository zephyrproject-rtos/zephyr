/*
 * Copyright (c) 2026 Texas Instruments
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_mspm_i2s

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#include <soc.h>

LOG_MODULE_REGISTER(i2s_mspm, CONFIG_I2S_LOG_LEVEL);

/* Power, reset and clock selection */
#define MSPM_I2S_PWREN         0x800
#define MSPM_I2S_RSTCTL        0x804
#define MSPM_I2S_CLKCFG        0x808
#define MSPM_I2S_PWREN_KEY     0x26000000U
#define MSPM_I2S_RSTCTL_KEY    0xB1000000U
#define MSPM_I2S_CLKCFG_KEY    0xA9000000U
#define MSPM_I2S_PWREN_ENABLE  BIT(0)
#define MSPM_I2S_RSTCTL_RESET  (BIT(1) | BIT(0))
#define MSPM_I2S_DAICLK_SYSOSC 0U
#define MSPM_I2S_DAICLK_HFCLK  1U

/* Interrupts */
#define MSPM_I2S_IMASK     0x1028
#define MSPM_I2S_MIS       0x1038
#define MSPM_I2S_ICLR      0x1048
/*
 * The WCLK error and TX underflow flags are not used: both are raised while the clocks start,
 * and a TX underrun is detected from the block queue instead.
 */
#define MSPM_I2S_INT_RXINT BIT(1)
#define MSPM_I2S_INT_TXINT BIT(2)
#define MSPM_I2S_INT_RXOVF BIT(3)
#define MSPM_I2S_INT_ALL   (GENMASK(4, 0) | BIT(15) | BIT(16))

/* Interface */
#define MSPM_I2S_FMTCFG     0x1100
#define MSPM_I2S_CLKCTL     0x1104
#define MSPM_I2S_STAT       0x1108
#define MSPM_I2S_IFLS       0x110C
#define MSPM_I2S_WCLKSRC    0x1110
#define MSPM_I2S_DIRCFG     0x1118
#define MSPM_I2S_TXDATA     0x1120
#define MSPM_I2S_RXDATA     0x1124
#define MSPM_I2S_WMASK(pin) (0x1148 + (pin) * 4U)
#define MSPM_I2S_WCLKDIV    0x1164
#define MSPM_I2S_BCLKDIV    0x1168

#define MSPM_I2S_FMTCFG_WORDLEN   GENMASK(4, 0)
#define MSPM_I2S_FMTCFG_DUALPHASE BIT(5)
#define MSPM_I2S_FMTCFG_SMPLEDGE  BIT(6)
#define MSPM_I2S_FMTCFG_MEMLEN32  BIT(7)
#define MSPM_I2S_FMTCFG_DATADLY   GENMASK(15, 8)
#define MSPM_I2S_FMTCFG_ENABLE    BIT(31)

#define MSPM_I2S_CLKCTL_WBEN      BIT(0)
#define MSPM_I2S_CLKCTL_WCLKPHASE GENMASK(2, 1)

#define MSPM_I2S_WCLKPHASE_SINGLE 0U
#define MSPM_I2S_WCLKPHASE_DUAL   1U
#define MSPM_I2S_WCLKPHASE_CUSTOM 2U

#define MSPM_I2S_STAT_RXFE  BIT(2)
#define MSPM_I2S_STAT_RXCLR BIT(4)
#define MSPM_I2S_STAT_TXFE  BIT(5)
#define MSPM_I2S_STAT_TXFF  BIT(6)
#define MSPM_I2S_STAT_TXCLR BIT(7)

#define MSPM_I2S_IFLS_TXSEL    GENMASK(2, 0)
#define MSPM_I2S_IFLS_TXCLR    BIT(3)
#define MSPM_I2S_IFLS_RXSEL    GENMASK(6, 4)
#define MSPM_I2S_IFLS_RXCLR    BIT(7)
/* TX: at or below half, TX: empty, RX: at least a quarter (one of 4 entries) */
#define MSPM_I2S_IFLS_HALF     2U
#define MSPM_I2S_IFLS_TX_EMPTY 5U
#define MSPM_I2S_IFLS_RX_ONE   1U

#define MSPM_I2S_WCLKSRC_EXT BIT(0)
#define MSPM_I2S_WCLKSRC_INT BIT(1)
#define MSPM_I2S_WCLKSRC_INV BIT(2)

/* DIRCFG has a 2-bit field per data pin, AD0 at bit 0 and AD1 at bit 4 */
#define MSPM_I2S_DIRCFG_SHIFT(pin) ((pin) * 4U)
#define MSPM_I2S_DIRCFG_IN         1U
#define MSPM_I2S_DIRCFG_OUT        2U

/* BCLKDIV accepts 2 to 1024, where 1024 is written as 0 */
#define MSPM_I2S_DIV_MIN  2U
#define MSPM_I2S_DIV_MAX  1024U
#define MSPM_I2S_DIV_MASK GENMASK(9, 0)

#define MSPM_I2S_WDIV_MAX       1023U
#define MSPM_I2S_WDIV_PHASE_MAX 255U
#define MSPM_I2S_MAX_CHANNELS   16U

/* Maximum bit clock from the device data sheet */
#define MSPM_I2S_BCLK_MAX_CONTROLLER 12500000U
#define MSPM_I2S_BCLK_MAX_TARGET     25000000U

#define MSPM_I2S_CLR_TIMEOUT_US 1000U

/* Warn when the bit clock is off by more than 1/RATE_ERR_DIV of the requested one */
#define MSPM_I2S_RATE_ERR_DIV 100U

struct queue_item {
	void *mem_block;
	size_t size;
};

/* Register values of a configured stream, written to the hardware at START */
struct mspm_i2s_regs {
	uint32_t fmtcfg;
	uint32_t clkctl;
	uint32_t wclksrc;
	uint32_t wmask;
	uint32_t wclkdiv;
	uint32_t bclkdiv;
	uint32_t bclk_hz;
};

enum mspm_i2s_phase {
	PHASE_RUN,
	/* Stop at the next block boundary */
	PHASE_STOP,
	/* Send every queued block, then stop (TX only) */
	PHASE_DRAIN,
	/* Wait for the TX FIFO to empty, then stop */
	PHASE_FLUSH,
};

struct mspm_i2s_stream {
	struct k_msgq queue;
	struct queue_item queue_buf[CONFIG_I2S_MSPM_BLOCK_COUNT];
	struct i2s_config cfg;
	struct mspm_i2s_regs regs;
	enum i2s_dir dir;
	enum i2s_state state;
	enum mspm_i2s_phase phase;
	void *mem_block;
	size_t cur_size;
	size_t pos;
	bool underrun;
};

struct mspm_i2s_config {
	DEVICE_MMIO_ROM;
	const struct pinctrl_dev_config *pcfg;
	const struct device *clk_dev;
	struct mspm0_sys_clock clk_subsys;
	void (*irq_config)(void);
	uint8_t daiclk;
	uint8_t data_pin;
};

/*
 * TX and RX are configured independently. They share one data pin and one clock
 * generator, so only one of them runs at a time: active points at that stream.
 */
struct mspm_i2s_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	struct mspm_i2s_stream tx;
	struct mspm_i2s_stream rx;
	struct mspm_i2s_stream *active;
};

static inline uint32_t i2s_rd(const struct device *dev, uint32_t off)
{
	return sys_read32(DEVICE_MMIO_GET(dev) + off);
}

static inline void i2s_wr(const struct device *dev, uint32_t off, uint32_t val)
{
	sys_write32(val, DEVICE_MMIO_GET(dev) + off);
}

static inline void i2s_rmw(const struct device *dev, uint32_t off, uint32_t clr, uint32_t set)
{
	i2s_wr(dev, off, (i2s_rd(dev, off) & ~clr) | set);
}

/* Words up to 16 bit use one 16-bit FIFO entry, memory holds 1, 2 or 4 bytes per word */
static inline uint8_t word_bytes(const struct i2s_config *cfg)
{
	return (cfg->word_size == 8U) ? 1U : (cfg->word_size == 16U) ? 2U : 4U;
}

static struct mspm_i2s_stream *stream_get(struct mspm_i2s_data *data, enum i2s_dir dir)
{
	return (dir == I2S_DIR_TX) ? &data->tx : &data->rx;
}

static void fifo_clear(const struct device *dev)
{
	const uint32_t clr = MSPM_I2S_IFLS_TXCLR | MSPM_I2S_IFLS_RXCLR;
	const uint32_t done = MSPM_I2S_STAT_TXCLR | MSPM_I2S_STAT_RXCLR;

	i2s_rmw(dev, MSPM_I2S_IFLS, 0, clr);
	if (!WAIT_FOR((i2s_rd(dev, MSPM_I2S_STAT) & done) == done, MSPM_I2S_CLR_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_WRN("FIFO clear timeout");
	}
	i2s_rmw(dev, MSPM_I2S_IFLS, clr, 0);
}

static void ifls_set(const struct device *dev, uint32_t txsel)
{
	i2s_wr(dev, MSPM_I2S_IFLS,
	       FIELD_PREP(MSPM_I2S_IFLS_TXSEL, txsel) |
		       FIELD_PREP(MSPM_I2S_IFLS_RXSEL, MSPM_I2S_IFLS_RX_ONE));
}

/* Reset and power the peripheral, then select its clock */
static void hw_reset(const struct device *dev)
{
	const struct mspm_i2s_config *config = dev->config;

	i2s_wr(dev, MSPM_I2S_RSTCTL, MSPM_I2S_RSTCTL_KEY | MSPM_I2S_RSTCTL_RESET);
	i2s_wr(dev, MSPM_I2S_PWREN, MSPM_I2S_PWREN_KEY | MSPM_I2S_PWREN_ENABLE);
	msp_delay_peripheral_startup();
	i2s_wr(dev, MSPM_I2S_CLKCFG, MSPM_I2S_CLKCFG_KEY | config->daiclk);
}

/* Call with lock held, s must be the active stream. */
static void hw_stop(const struct device *dev, struct mspm_i2s_stream *s)
{
	struct mspm_i2s_data *data = dev->data;

	i2s_wr(dev, MSPM_I2S_IMASK, 0);
	i2s_rmw(dev, MSPM_I2S_FMTCFG, MSPM_I2S_FMTCFG_ENABLE, 0);
	/* The clocks must stay off for at least 4 BCLK periods before a restart */
	k_busy_wait(DIV_ROUND_UP(4U * USEC_PER_SEC, s->regs.bclk_hz));
	/* A disabled module can leave WCLK at either level, only a reset restores it */
	hw_reset(dev);
	data->active = NULL;
}

static void stream_free_mem_block(struct mspm_i2s_stream *s)
{
	if (s->mem_block != NULL) {
		k_mem_slab_free(s->cfg.mem_slab, s->mem_block);
		s->mem_block = NULL;
	}
}

static void stream_queue_drop(struct mspm_i2s_stream *s)
{
	struct queue_item b;

	while (k_msgq_get(&s->queue, &b, K_NO_WAIT) == 0) {
		k_mem_slab_free(s->cfg.mem_slab, b.mem_block);
	}
}

/* Call with lock held, s must be the active stream. */
static void stream_end(const struct device *dev, struct mspm_i2s_stream *s, enum i2s_state state)
{
	if (s->dir == I2S_DIR_TX) {
		/*
		 * Let the shift register send the last frame. This spins once per stream end,
		 * for one frame period, and the TRM requires the wait before the reset.
		 */
		k_busy_wait(DIV_ROUND_UP(USEC_PER_SEC, s->cfg.frame_clk_freq));
	}
	hw_stop(dev, s);
	stream_free_mem_block(s);
	s->state = state;
}

enum tx_fill_result {
	TX_FILL_MORE,
	TX_FILL_DONE,
	TX_FILL_UNDERRUN,
};

/* Call with lock held. */
static enum tx_fill_result tx_fill(const struct device *dev, struct mspm_i2s_stream *s)
{
	const uint8_t wb = word_bytes(&s->cfg);
	struct queue_item b;
	uint8_t *src;

	while ((i2s_rd(dev, MSPM_I2S_STAT) & MSPM_I2S_STAT_TXFF) == 0U) {
		if (s->mem_block == NULL) {
			/* STOP ends at a block boundary, DRAIN empties the queue */
			if (s->phase == PHASE_STOP) {
				return TX_FILL_DONE;
			}
			if (k_msgq_get(&s->queue, &b, K_NO_WAIT) != 0) {
				return (s->phase == PHASE_DRAIN) ? TX_FILL_DONE : TX_FILL_UNDERRUN;
			}
			s->mem_block = b.mem_block;
			s->cur_size = b.size;
			s->pos = 0;
		}

		src = (uint8_t *)s->mem_block + s->pos;
		if (wb == 1U) {
			/* An 8-bit word sits in the low byte of the 16-bit entry */
			i2s_wr(dev, MSPM_I2S_TXDATA, *src);
		} else {
			i2s_wr(dev, MSPM_I2S_TXDATA,
			       (wb == 2U) ? *(uint16_t *)src : *(uint32_t *)src);
		}
		s->pos += wb;

		if (s->pos >= s->cur_size) {
			stream_free_mem_block(s);
		}
	}

	return TX_FILL_MORE;
}

/* Call with lock held. */
static void tx_service(const struct device *dev, struct mspm_i2s_stream *s)
{
	if (s->phase != PHASE_FLUSH) {
		switch (tx_fill(dev, s)) {
		case TX_FILL_UNDERRUN:
			/*
			 * Send what is still in the FIFO, then report the underrun. The ISR does
			 * not print: a blocking log here starves the other I2S instance.
			 */
			s->underrun = true;
			__fallthrough;
		case TX_FILL_DONE:
			/* Interrupt again once the FIFO is empty */
			s->phase = PHASE_FLUSH;
			ifls_set(dev, MSPM_I2S_IFLS_TX_EMPTY);
			break;
		default:
			return;
		}
	}

	if ((i2s_rd(dev, MSPM_I2S_STAT) & MSPM_I2S_STAT_TXFE) != 0U) {
		stream_end(dev, s, s->underrun ? I2S_STATE_ERROR : I2S_STATE_READY);
	}
}

/* Call with lock held. */
static void rx_service(const struct device *dev, struct mspm_i2s_stream *s)
{
	const uint8_t wb = word_bytes(&s->cfg);
	struct queue_item b;
	uint8_t *dst;
	uint32_t val;

	while ((i2s_rd(dev, MSPM_I2S_STAT) & MSPM_I2S_STAT_RXFE) == 0U) {
		if (s->mem_block == NULL) {
			if (k_mem_slab_alloc(s->cfg.mem_slab, &s->mem_block, K_NO_WAIT) != 0) {
				LOG_DBG("RX overrun: no free memory block");
				stream_end(dev, s, I2S_STATE_ERROR);
				return;
			}
			s->cur_size = s->cfg.block_size;
			s->pos = 0;
		}

		val = i2s_rd(dev, MSPM_I2S_RXDATA);
		dst = (uint8_t *)s->mem_block + s->pos;
		if (wb == 1U) {
			*dst = (uint8_t)val;
		} else if (wb == 2U) {
			*(uint16_t *)dst = (uint16_t)val;
		} else {
			*(uint32_t *)dst = val;
		}
		s->pos += wb;

		if (s->pos < s->cur_size) {
			continue;
		}

		b.mem_block = s->mem_block;
		b.size = s->cur_size;
		s->mem_block = NULL;
		if (k_msgq_put(&s->queue, &b, K_NO_WAIT) != 0) {
			k_mem_slab_free(s->cfg.mem_slab, b.mem_block);
			LOG_DBG("RX overrun: queue full");
			stream_end(dev, s, I2S_STATE_ERROR);
			return;
		}
		if (s->phase == PHASE_STOP) {
			stream_end(dev, s, I2S_STATE_READY);
			return;
		}
	}
}

static void mspm_i2s_isr(const struct device *dev)
{
	struct mspm_i2s_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	struct mspm_i2s_stream *s = data->active;
	uint32_t mis = i2s_rd(dev, MSPM_I2S_MIS);

	i2s_wr(dev, MSPM_I2S_ICLR, mis);

	if (s == NULL) {
		goto out;
	}

	if (s->dir == I2S_DIR_TX) {
		tx_service(dev, s);
	} else {
		/* Drain the FIFO first: a STOP that completes on this block is no overrun */
		rx_service(dev, s);
		if (data->active == s && (mis & MSPM_I2S_INT_RXOVF) != 0U) {
			LOG_DBG("RX overrun");
			stream_end(dev, s, I2S_STATE_ERROR);
		}
	}

out:
	k_spin_unlock(&data->lock, key);
}

static int mspm_i2s_compute(const struct device *dev, const struct i2s_config *cfg, bool controller,
			    struct mspm_i2s_regs *r)
{
	const struct mspm_i2s_config *config = dev->config;
	struct mspm0_sys_clock subsys = config->clk_subsys;
	uint32_t fmt = cfg->format & I2S_FMT_DATA_FORMAT_MASK;
	uint32_t channels = cfg->channels;
	uint32_t phase, datadly, frame_bits, high, rate;
	uint64_t err, bclk_hz;
	bool dual, sample_rising, wclk_inv;
	int ret;

	if (cfg->word_size != 8U && cfg->word_size != 16U && cfg->word_size != 24U &&
	    cfg->word_size != 32U) {
		LOG_ERR("unsupported word size %u", cfg->word_size);
		return -EINVAL;
	}

	/* Recipes from the TRM I2S/TDM format configuration tables */
	switch (fmt) {
	case I2S_FMT_DATA_FORMAT_I2S:
		dual = true;
		datadly = 1U;
		sample_rising = true;
		wclk_inv = true;
		break;
	case I2S_FMT_DATA_FORMAT_LEFT_JUSTIFIED:
	case I2S_FMT_DATA_FORMAT_RIGHT_JUSTIFIED:
		/* The slot is as wide as the word, so DATADLY (slot - word) is 0 as in LJ */
		dual = true;
		datadly = 0U;
		sample_rising = true;
		wclk_inv = false;
		break;
	case I2S_FMT_DATA_FORMAT_PCM_SHORT:
		dual = false;
		datadly = 1U;
		sample_rising = false;
		wclk_inv = false;
		break;
	case I2S_FMT_DATA_FORMAT_PCM_LONG:
		dual = false;
		datadly = 0U;
		sample_rising = false;
		wclk_inv = false;
		break;
	default:
		LOG_ERR("unsupported data format");
		return -EINVAL;
	}

	if (channels == 0U || channels > (dual ? 2U : MSPM_I2S_MAX_CHANNELS)) {
		LOG_ERR("unsupported channel count %u", channels);
		return -EINVAL;
	}

	if (dual) {
		/* A frame has two words, even if the application passes one channel */
		channels = 2U;
	}

	if ((cfg->format & I2S_FMT_BIT_CLK_INV) != 0U) {
		sample_rising = !sample_rising;
	}
	if ((cfg->format & I2S_FMT_FRAME_CLK_INV) != 0U) {
		wclk_inv = !wclk_inv;
	}

	if (cfg->mem_slab == NULL || cfg->block_size == 0U ||
	    (cfg->block_size % (channels * word_bytes(cfg))) != 0U ||
	    cfg->block_size > cfg->mem_slab->info.block_size) {
		LOG_ERR("invalid memory block configuration");
		return -EINVAL;
	}

	frame_bits = channels * cfg->word_size;
	if (dual) {
		phase = MSPM_I2S_WCLKPHASE_DUAL;
		r->wclkdiv = cfg->word_size;
		r->wmask = 0x3U;
	} else if (fmt == I2S_FMT_DATA_FORMAT_PCM_SHORT) {
		phase = MSPM_I2S_WCLKPHASE_SINGLE;
		r->wclkdiv = frame_bits - 1U;
		r->wmask = BIT(channels) - 1U;
		if (r->wclkdiv > MSPM_I2S_WDIV_MAX) {
			return -EINVAL;
		}
	} else {
		/* The WCLK pulse is half a frame, which cuts a single slot short */
		if (channels < 2U) {
			LOG_ERR("PCM long needs at least 2 slots");
			return -EINVAL;
		}
		phase = MSPM_I2S_WCLKPHASE_CUSTOM;
		high = frame_bits / 2U;
		if (high > MSPM_I2S_WDIV_PHASE_MAX || frame_bits - high > MSPM_I2S_WDIV_PHASE_MAX) {
			return -EINVAL;
		}
		r->wclkdiv = high | ((frame_bits - high) << 8);
		r->wmask = BIT(channels) - 1U;
	}

	bclk_hz = (uint64_t)cfg->frame_clk_freq * frame_bits;
	if (bclk_hz == 0U ||
	    bclk_hz > (controller ? MSPM_I2S_BCLK_MAX_CONTROLLER : MSPM_I2S_BCLK_MAX_TARGET)) {
		LOG_ERR("bit clock out of range: %u Hz x %u bits", cfg->frame_clk_freq, frame_bits);
		return -EINVAL;
	}
	r->bclk_hz = (uint32_t)bclk_hz;

	r->bclkdiv = MSPM_I2S_DIV_MIN;
	if (controller) {
		ret = clock_control_get_rate(config->clk_dev, &subsys, &rate);
		if (ret < 0) {
			return ret;
		}
		r->bclkdiv = DIV_ROUND_CLOSEST(rate, r->bclk_hz);
		if (r->bclkdiv < MSPM_I2S_DIV_MIN || r->bclkdiv > MSPM_I2S_DIV_MAX) {
			LOG_ERR("bit clock %u Hz not reachable from %u Hz", r->bclk_hz, rate);
			return -EINVAL;
		}
		err = (uint64_t)r->bclkdiv * r->bclk_hz;
		err = (err > rate) ? err - rate : rate - err;
		if (err * MSPM_I2S_RATE_ERR_DIV > rate) {
			LOG_WRN("frame clock %u Hz requested, %u Hz achieved", cfg->frame_clk_freq,
				rate / (r->bclkdiv * frame_bits));
		}
	}

	r->fmtcfg = FIELD_PREP(MSPM_I2S_FMTCFG_WORDLEN, cfg->word_size - 1U) |
		    FIELD_PREP(MSPM_I2S_FMTCFG_DATADLY, datadly) |
		    (dual ? MSPM_I2S_FMTCFG_DUALPHASE : 0U) |
		    (sample_rising ? MSPM_I2S_FMTCFG_SMPLEDGE : 0U) |
		    ((word_bytes(cfg) == 4U) ? MSPM_I2S_FMTCFG_MEMLEN32 : 0U);
	r->clkctl = FIELD_PREP(MSPM_I2S_CLKCTL_WCLKPHASE, phase);
	r->wclksrc = (controller ? MSPM_I2S_WCLKSRC_INT : MSPM_I2S_WCLKSRC_EXT) |
		     (wclk_inv ? MSPM_I2S_WCLKSRC_INV : 0U);

	return 0;
}

/* Call with lock held, no stream may be active. */
static void stream_start(const struct device *dev, struct mspm_i2s_stream *s)
{
	const struct mspm_i2s_config *config = dev->config;
	struct mspm_i2s_data *data = dev->data;
	const struct mspm_i2s_regs *r = &s->regs;
	const bool tx = (s->dir == I2S_DIR_TX);

	i2s_wr(dev, MSPM_I2S_FMTCFG, r->fmtcfg);
	i2s_wr(dev, MSPM_I2S_CLKCTL, r->clkctl);
	i2s_wr(dev, MSPM_I2S_WCLKSRC, r->wclksrc);
	i2s_wr(dev, MSPM_I2S_WCLKDIV, r->wclkdiv);
	i2s_wr(dev, MSPM_I2S_BCLKDIV, r->bclkdiv & MSPM_I2S_DIV_MASK);
	i2s_wr(dev, MSPM_I2S_DIRCFG,
	       (tx ? MSPM_I2S_DIRCFG_OUT : MSPM_I2S_DIRCFG_IN)
		       << MSPM_I2S_DIRCFG_SHIFT(config->data_pin));
	i2s_wr(dev, MSPM_I2S_WMASK(config->data_pin), r->wmask);
	ifls_set(dev, MSPM_I2S_IFLS_HALF);
	fifo_clear(dev);

	i2s_wr(dev, MSPM_I2S_ICLR, MSPM_I2S_INT_ALL);
	i2s_rmw(dev, MSPM_I2S_FMTCFG, 0, MSPM_I2S_FMTCFG_ENABLE);

	data->active = s;
	s->phase = PHASE_RUN;
	s->underrun = false;
	if (tx) {
		/* An underrun here is reported by the next FIFO interrupt */
		(void)tx_fill(dev, s);
	}
	s->state = I2S_STATE_RUNNING;

	if ((r->wclksrc & MSPM_I2S_WCLKSRC_INT) != 0U) {
		i2s_rmw(dev, MSPM_I2S_CLKCTL, 0, MSPM_I2S_CLKCTL_WBEN);
	}
	/* Enabling the module with an empty TX FIFO latches an underflow, drop it */
	i2s_wr(dev, MSPM_I2S_ICLR, MSPM_I2S_INT_ALL);
	i2s_rmw(dev, MSPM_I2S_IMASK, 0,
		tx ? MSPM_I2S_INT_TXINT : (MSPM_I2S_INT_RXINT | MSPM_I2S_INT_RXOVF));
}

static int mspm_i2s_configure(const struct device *dev, enum i2s_dir dir,
			      const struct i2s_config *cfg)
{
	struct mspm_i2s_data *data = dev->data;
	uint32_t target = cfg->options & (I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET);
	struct mspm_i2s_regs r = {0};
	struct mspm_i2s_stream *s;
	k_spinlock_key_t key;
	int ret = 0;

	if (dir == I2S_DIR_BOTH) {
		return -ENOSYS;
	}
	if (dir != I2S_DIR_RX && dir != I2S_DIR_TX) {
		return -EINVAL;
	}

	if (cfg->frame_clk_freq != 0U) {
		if ((cfg->options &
		     (I2S_OPT_BIT_CLK_GATED | I2S_OPT_LOOPBACK | I2S_OPT_PINGPONG)) != 0U ||
		    (target != 0U &&
		     target != (I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET)) ||
		    (cfg->format & I2S_FMT_DATA_ORDER_LSB) != 0U) {
			LOG_ERR("unsupported options or format");
			return -EINVAL;
		}

		ret = mspm_i2s_compute(dev, cfg, target == 0U, &r);
		if (ret < 0) {
			return ret;
		}
	}

	s = stream_get(data, dir);
	key = k_spin_lock(&data->lock);

	if (s->state != I2S_STATE_NOT_READY && s->state != I2S_STATE_READY) {
		ret = -EIO;
		goto out;
	}

	stream_queue_drop(s);
	if (cfg->frame_clk_freq == 0U) {
		s->state = I2S_STATE_NOT_READY;
		goto out;
	}

	/* The hardware is programmed when the stream starts */
	s->cfg = *cfg;
	s->regs = r;
	s->state = I2S_STATE_READY;

out:
	k_spin_unlock(&data->lock, key);

	return ret;
}

static const struct i2s_config *mspm_i2s_config_get(const struct device *dev, enum i2s_dir dir)
{
	struct mspm_i2s_data *data = dev->data;
	struct mspm_i2s_stream *s;

	if (dir != I2S_DIR_RX && dir != I2S_DIR_TX) {
		return NULL;
	}

	s = stream_get(data, dir);

	return (s->state == I2S_STATE_NOT_READY) ? NULL : &s->cfg;
}

static enum i2s_state mspm_i2s_get_state(const struct device *dev, enum i2s_dir dir)
{
	struct mspm_i2s_data *data = dev->data;

	if (dir != I2S_DIR_RX && dir != I2S_DIR_TX) {
		return I2S_STATE_UNKNOWN;
	}

	return stream_get(data, dir)->state;
}

static int mspm_i2s_read(const struct device *dev, void **mem_block, size_t *size)
{
	struct mspm_i2s_data *data = dev->data;
	struct mspm_i2s_stream *s = &data->rx;
	struct queue_item b;
	k_timeout_t timeout;

	if (s->state == I2S_STATE_NOT_READY) {
		return -EIO;
	}

	/* Blocks queued before an error can still be read, but none will arrive */
	timeout = (s->state == I2S_STATE_ERROR) ? K_NO_WAIT : SYS_TIMEOUT_MS(s->cfg.timeout);

	if (k_msgq_get(&s->queue, &b, timeout) != 0) {
		if (s->state == I2S_STATE_ERROR) {
			return -EIO;
		}
		return (s->cfg.timeout == 0) ? -EBUSY : -EAGAIN;
	}

	*mem_block = b.mem_block;
	*size = b.size;

	return 0;
}

static int mspm_i2s_write(const struct device *dev, void *mem_block, size_t size)
{
	struct mspm_i2s_data *data = dev->data;
	struct mspm_i2s_stream *s = &data->tx;
	struct queue_item b = {.mem_block = mem_block, .size = size};

	if (s->state != I2S_STATE_READY && s->state != I2S_STATE_RUNNING) {
		return -EIO;
	}

	if (size == 0U || size > s->cfg.block_size || (size % word_bytes(&s->cfg)) != 0U) {
		return -EINVAL;
	}

	if (k_msgq_put(&s->queue, &b, SYS_TIMEOUT_MS(s->cfg.timeout)) != 0) {
		return (s->cfg.timeout == 0) ? -EBUSY : -EAGAIN;
	}

	return 0;
}

static int mspm_i2s_trigger(const struct device *dev, enum i2s_dir dir, enum i2s_trigger_cmd cmd)
{
	struct mspm_i2s_data *data = dev->data;
	struct mspm_i2s_stream *s;
	k_spinlock_key_t key;
	int ret = 0;

	if (dir == I2S_DIR_BOTH) {
		return -ENOSYS;
	}
	if (dir != I2S_DIR_RX && dir != I2S_DIR_TX) {
		return -EINVAL;
	}

	s = stream_get(data, dir);
	key = k_spin_lock(&data->lock);

	if (s->state == I2S_STATE_NOT_READY) {
		ret = -EIO;
		goto out;
	}

	switch (cmd) {
	case I2S_TRIGGER_START:
		if (s->state != I2S_STATE_READY ||
		    (dir == I2S_DIR_TX && k_msgq_num_used_get(&s->queue) == 0U)) {
			ret = -EIO;
			break;
		}
		/* Both directions share the data pin and the clock generator */
		if (data->active != NULL) {
			LOG_ERR("the other direction is running");
			ret = -EIO;
			break;
		}
		stream_start(dev, s);
		break;
	case I2S_TRIGGER_STOP:
	case I2S_TRIGGER_DRAIN:
		if (s->state != I2S_STATE_RUNNING) {
			ret = -EIO;
			break;
		}
		/* An underrun already flushing the FIFO keeps its phase */
		if (s->phase == PHASE_RUN) {
			s->phase = (cmd == I2S_TRIGGER_DRAIN && dir == I2S_DIR_TX) ? PHASE_DRAIN
										   : PHASE_STOP;
		}
		s->state = I2S_STATE_STOPPING;
		break;
	case I2S_TRIGGER_DROP:
		if (data->active == s) {
			hw_stop(dev, s);
		}
		stream_free_mem_block(s);
		stream_queue_drop(s);
		s->state = I2S_STATE_READY;
		break;
	case I2S_TRIGGER_PREPARE:
		if (s->state != I2S_STATE_ERROR) {
			ret = -EIO;
			break;
		}
		stream_queue_drop(s);
		s->state = I2S_STATE_READY;
		break;
	default:
		ret = -EINVAL;
		break;
	}

out:
	k_spin_unlock(&data->lock, key);

	return ret;
}

static void stream_init(struct mspm_i2s_stream *s, enum i2s_dir dir)
{
	s->dir = dir;
	k_msgq_init(&s->queue, (char *)s->queue_buf, sizeof(struct queue_item),
		    ARRAY_SIZE(s->queue_buf));
}

static int mspm_i2s_init(const struct device *dev)
{
	const struct mspm_i2s_config *config = dev->config;
	struct mspm_i2s_data *data = dev->data;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	if (!device_is_ready(config->clk_dev)) {
		return -ENODEV;
	}

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	hw_reset(dev);

	stream_init(&data->tx, I2S_DIR_TX);
	stream_init(&data->rx, I2S_DIR_RX);

	config->irq_config();

	return 0;
}

static DEVICE_API(i2s, mspm_i2s_driver_api) = {
	.configure = mspm_i2s_configure,
	.config_get = mspm_i2s_config_get,
	.get_state = mspm_i2s_get_state,
	.read = mspm_i2s_read,
	.write = mspm_i2s_write,
	.trigger = mspm_i2s_trigger,
};

#define MSPM_I2S_CLK(n) DT_INST_CLOCKS_CELL(n, clk)

#define MSPM_I2S_INIT(n)                                                                           \
	BUILD_ASSERT(MSPM_I2S_CLK(n) == MSPM0_CLOCK_SYSOSC ||                                      \
			     MSPM_I2S_CLK(n) == MSPM0_CLOCK_HFCLK,                                 \
		     "I2S clock must be MSPM0_CLOCK_SYSOSC or MSPM0_CLOCK_HFCLK");                 \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static void mspm_i2s_irq_config_##n(void)                                                  \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), mspm_i2s_isr,               \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static const struct mspm_i2s_config mspm_i2s_config_##n = {                                \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                  \
		.clk_subsys = MSPM0_CLOCK_SUBSYS_FN(n),                                            \
		.irq_config = mspm_i2s_irq_config_##n,                                             \
		.data_pin = DT_INST_PROP(n, ti_data_pin),                                          \
		.daiclk = (MSPM_I2S_CLK(n) == MSPM0_CLOCK_HFCLK) ? MSPM_I2S_DAICLK_HFCLK           \
								 : MSPM_I2S_DAICLK_SYSOSC,         \
	};                                                                                         \
	static struct mspm_i2s_data mspm_i2s_data_##n;                                             \
	DEVICE_DT_INST_DEFINE(n, mspm_i2s_init, NULL, &mspm_i2s_data_##n, &mspm_i2s_config_##n,    \
			      POST_KERNEL, CONFIG_I2S_INIT_PRIORITY, &mspm_i2s_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MSPM_I2S_INIT)
