/*
 * Copyright (c) 2026 Nainaiu Rakhaine
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_ADI_MAX30003_H_
#define ZEPHYR_DRIVERS_SENSOR_ADI_MAX30003_H_

#include <stddef.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/max30003.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/util.h>

/* ECG FIFO depth in samples. */
#define MAX30003_FIFO_DEPTH 32

/* Per-sample flag (FIFO ETAG): sample taken during fast recovery. */
#define MAX30003_FLAG_FAST BIT(0)

/* Digital low-pass filter. */
enum max30003_low_pass {
	MAX30003_LPF_BYPASS, /* Low-pass filter off. */
	MAX30003_LPF_40HZ, /* 40 Hz nominal corner. */
	MAX30003_LPF_100HZ, /* 100 Hz nominal corner. */
	MAX30003_LPF_150HZ, /* 150 Hz nominal corner. */
};

/* Fast recovery mode (MNGR_DYN FAST). */
enum max30003_fast_recovery {
	/* Normal operation. */
	MAX30003_FAST_OFF,
	/* Fast recovery forced on until set back to OFF. */
	MAX30003_FAST_MANUAL,
	/* Fast recovery starts automatically after saturation. */
	MAX30003_FAST_AUTO,
};

/*
 * @brief Complete chip configuration.
 *
 * Validated as a whole before anything is written.
 */
struct max30003_settings {
	/* Samples per second: 125, 128, 200, 250, 256, 500 or 512. */
	uint16_t sample_rate;
	/* ECG gain in V/V: 20, 40, 80 or 160. */
	uint8_t gain;
	/* 0.5 Hz digital high-pass filter. */
	bool high_pass;
	/* Digital low-pass filter. */
	enum max30003_low_pass low_pass;
	/* Swap ECGP and ECGN. */
	bool invert_polarity;

	/* Input bias resistance in megaohms: 0 (off), 50, 100 or 200. */
	uint8_t bias_mohm;
	/* Apply the bias to ECGP. */
	bool bias_positive;
	/* Apply the bias to ECGN. */
	bool bias_negative;

	/* DC lead-off current in nA: 0 (off), 5, 10, 20, 50 or 100. */
	uint8_t lead_off_current_na;
	/* Lead-off threshold, VMID +/- this many mV: 300, 400, 450 or 500. */
	uint16_t lead_off_threshold_mv;
	/* false: ECGP pulled up, ECGN pulled down. true: the reverse. */
	bool lead_off_reverse_polarity;

	/* Fast recovery mode. */
	enum max30003_fast_recovery fast_recovery;
	/* Automatic fast recovery threshold, in units of 2048 counts (0 to 63). */
	uint8_t fast_threshold;

	/* On-chip R-to-R (QRS) detector. */
	bool rtor_enable;
	/* Averaging window, in R-to-R periods of about 7.8 ms: 6 to 28, even. */
	uint8_t rtor_window;
	/* R-to-R gain: 0 for automatic, or 1, 2, 4 ... 16384. */
	uint16_t rtor_gain;
	/* Peak averaging: 2, 4, 8 or 16 beats. */
	uint8_t rtor_peak_average;
	/* Detection threshold, sixteenths of the peak average: 1 to 16. */
	uint8_t rtor_peak_threshold;
	/* Minimum hold-off after a beat, in R-to-R periods: 0 to 63. */
	uint8_t rtor_holdoff;
	/* Interval averaging for the adaptive hold-off: 2, 4, 8 or 16 beats. */
	uint8_t rtor_interval_average;
	/* Adaptive hold-off scale, eighths of the average interval: 0 (off) to 7. */
	uint8_t rtor_holdoff_scale;

	/* Unread samples that raise SENSOR_TRIG_FIFO_WATERMARK (1 to 32). */
	uint8_t fifo_watermark;
	/* SENSOR_TRIG_DATA_READY every N samples: 1, 2, 4 or 16. */
	uint8_t data_ready_interval;
};

/*
 * @brief Convert ADC counts to input-referred microvolts.
 *
 * V = counts * VREF / (2^17 * gain), VREF = 1 V.
 */
static inline int32_t max30003_counts_to_uv(int32_t counts, int gain)
{
	return (int32_t)(((int64_t)counts * 1000000) / ((int64_t)131072 * gain));
}

/* Master clock (FMSTR) in Hz for the active sample rate. */
uint32_t max30003_master_clock_hz(const struct device *dev);
/* Real sample period in ns (scaled by the actual FCLK). */
uint32_t max30003_sample_period_ns(const struct device *dev);

/* Events reported in a read/stream buffer (has_trigger). */
#define MAX30003_EVT_WATERMARK BIT(0)
#define MAX30003_EVT_OVERFLOW  BIT(1)

/*
 * Buffer filled by the read/stream (RTIO) path and parsed by the decoder:
 * signed ADC counts, oldest first. timestamp_ns is the time of the newest
 * sample, within one sample period.
 */
struct max30003_encoded_data {
	uint64_t timestamp_ns;
	uint32_t period_ns;
	uint8_t gain;
	uint8_t count;
	uint8_t events;
	uint8_t reserved;
	int32_t samples[MAX30003_FIFO_DEPTH];
};

/* Buffer size for n samples. */
#define MAX30003_ENCODED_SIZE(n)                                                                   \
	(offsetof(struct max30003_encoded_data, samples) + (n) * sizeof(int32_t))

/* Register map (24-bit registers). */
#define MAX30003_REG_NO_OP          0x00
#define MAX30003_REG_STATUS         0x01
#define MAX30003_REG_EN_INT         0x02
#define MAX30003_REG_EN_INT2        0x03
#define MAX30003_REG_MNGR_INT       0x04
#define MAX30003_REG_MNGR_DYN       0x05
#define MAX30003_REG_SW_RST         0x08
#define MAX30003_REG_SYNCH          0x09
#define MAX30003_REG_FIFO_RST       0x0A
#define MAX30003_REG_INFO           0x0F
#define MAX30003_REG_CNFG_GEN       0x10
#define MAX30003_REG_CNFG_CAL       0x12
#define MAX30003_REG_CNFG_EMUX      0x14
#define MAX30003_REG_CNFG_ECG       0x15
#define MAX30003_REG_CNFG_RTOR1     0x1D
#define MAX30003_REG_CNFG_RTOR2     0x1E
#define MAX30003_REG_ECG_FIFO_BURST 0x20
#define MAX30003_REG_ECG_FIFO       0x21
#define MAX30003_REG_RTOR           0x25

/* STATUS and EN_INT share bit positions (public MAX30003_STATUS_*). */
#define MAX30003_INT_EINT      MAX30003_STATUS_EINT
#define MAX30003_INT_EOVF      MAX30003_STATUS_EOVF
#define MAX30003_INT_FSTINT    MAX30003_STATUS_FSTINT
#define MAX30003_INT_DCLOFFINT MAX30003_STATUS_DCLOFFINT
#define MAX30003_INT_LONINT    MAX30003_STATUS_LONINT
#define MAX30003_INT_RRINT     MAX30003_STATUS_RRINT
#define MAX30003_INT_SAMP      MAX30003_STATUS_SAMP
#define MAX30003_INT_PLLINT    MAX30003_STATUS_PLLINT
#define MAX30003_STATUS_LDOFF  GENMASK(3, 0)

/* Conditions that stay asserted while they last: masked after they fire. */
#define MAX30003_INT_LEVEL                                                                         \
	(MAX30003_INT_FSTINT | MAX30003_INT_DCLOFFINT | MAX30003_INT_LONINT | MAX30003_INT_PLLINT)

#define MAX30003_EN_INT_INTB_TYPE GENMASK(1, 0)
#define MAX30003_INTB_OD_PULLUP 3 /* open drain with internal 125 kOhm pull-up */

/* FIFO word: ETAG in bits 5:3. */
#define MAX30003_ETAG_VALID     0
#define MAX30003_ETAG_FAST      1
#define MAX30003_ETAG_VALID_EOF 2
#define MAX30003_ETAG_FAST_EOF  3
#define MAX30003_ETAG_EMPTY     6
#define MAX30003_ETAG_OVERFLOW  7

/* Signed 18-bit ECG sample from a 24-bit FIFO word (bits 23:6). */
static inline int32_t max30003_word_sample(uint32_t word)
{
	int32_t v = (int32_t)((word >> 6) & 0x3FFFF);

	return (v & 0x20000) ? v - 0x40000 : v;
}

/* ETAG of a 24-bit FIFO word. */
static inline uint8_t max30003_word_etag(uint32_t word)
{
	return (word >> 3) & 0x7;
}

/* MNGR_INT */
#define MAX30003_MNGR_INT_EFIT      GENMASK(23, 19)
#define MAX30003_MNGR_INT_CLR_FAST  BIT(6)
#define MAX30003_MNGR_INT_CLR_RRINT GENMASK(5, 4)
#define MAX30003_MNGR_INT_CLR_SAMP  BIT(2)
#define MAX30003_MNGR_INT_SAMP_IT   GENMASK(1, 0)

/* MNGR_DYN */
#define MAX30003_MNGR_DYN_FAST     GENMASK(23, 22)
#define MAX30003_MNGR_DYN_FAST_TH  GENMASK(21, 16)

/* CNFG_GEN */
#define MAX30003_GEN_EN_ULP_LON    GENMASK(23, 22)
#define MAX30003_GEN_FMSTR         GENMASK(21, 20)
#define MAX30003_GEN_EN_ECG        BIT(19)
#define MAX30003_GEN_EN_DCLOFF     GENMASK(13, 12)
#define MAX30003_GEN_DCLOFF_IPOL   BIT(11)
#define MAX30003_GEN_DCLOFF_IMAG   GENMASK(10, 8)
#define MAX30003_GEN_DCLOFF_VTH    GENMASK(7, 6)
#define MAX30003_GEN_EN_RBIAS      GENMASK(5, 4)
#define MAX30003_GEN_RBIASV        GENMASK(3, 2)
#define MAX30003_GEN_RBIASP        BIT(1)
#define MAX30003_GEN_RBIASN        BIT(0)

/* CNFG_CAL */
#define MAX30003_CAL_EN_VCAL       BIT(22)
#define MAX30003_CAL_VMODE         BIT(21)
#define MAX30003_CAL_VMAG          BIT(20)
#define MAX30003_CAL_FCAL          GENMASK(14, 12)
#define MAX30003_CAL_FIFTY         BIT(11)
#define MAX30003_CAL_THIGH         GENMASK(10, 0)

/* CNFG_EMUX */
#define MAX30003_EMUX_POL          BIT(23)
#define MAX30003_EMUX_OPENP        BIT(21)
#define MAX30003_EMUX_OPENN        BIT(20)
#define MAX30003_EMUX_CALP_SEL     GENMASK(19, 18)
#define MAX30003_EMUX_CALN_SEL     GENMASK(17, 16)
#define MAX30003_EMUX_CAL_SOURCES  (MAX30003_EMUX_OPENP | MAX30003_EMUX_OPENN |       \
				    FIELD_PREP(MAX30003_EMUX_CALP_SEL, 2) |            \
				    FIELD_PREP(MAX30003_EMUX_CALN_SEL, 3))

/* CNFG_ECG */
#define MAX30003_ECG_RATE          GENMASK(23, 22)
#define MAX30003_ECG_GAIN          GENMASK(17, 16)
#define MAX30003_ECG_DHPF          BIT(14)
#define MAX30003_ECG_DLPF          GENMASK(13, 12)

/* CNFG_RTOR1 */
#define MAX30003_RTOR1_WNDW        GENMASK(23, 20)
#define MAX30003_RTOR1_GAIN        GENMASK(19, 16)
#define MAX30003_RTOR1_EN          BIT(15)
#define MAX30003_RTOR1_PAVG        GENMASK(13, 12)
#define MAX30003_RTOR1_PTSF        GENMASK(11, 8)

/* CNFG_RTOR2 */
#define MAX30003_RTOR2_HOFF        GENMASK(21, 16)
#define MAX30003_RTOR2_RAVG        GENMASK(13, 12)
#define MAX30003_RTOR2_RHSF        GENMASK(10, 8)

#define MAX30003_INFO_ID_MASK      GENMASK(23, 20)
#define MAX30003_INFO_ID           0x5

/* Register values derived from a validated settings set. */
struct max30003_regs {
	uint32_t gen;
	uint32_t ecg;
	uint32_t emux;
	uint32_t rtor1;
	uint32_t rtor2;
	uint32_t mngr_int;
	uint32_t mngr_dyn;
	uint8_t rate_idx;
};

struct max30003_config {
	struct spi_dt_spec spi;
#ifdef CONFIG_SENSOR_MAX30003_TRIGGER
	struct gpio_dt_spec int_gpio;
#endif
	struct pwm_dt_spec fclk_pwm;
	bool has_fclk_pwm;
	uint32_t fclk_hz;
	struct max30003_settings defaults;
};

struct max30003_data {
	struct k_mutex lock;
	struct max30003_settings cur;
	uint8_t rate_idx;
	/* Calibration source state (cal valid while calibrating). */
	bool calibrating;
	struct max30003_calibration cal;
	bool standby;
	/* Newest sample and R-to-R result. */
	int32_t raw;
	bool have_sample;
	uint32_t rr_us;
	bool have_rr;
	uint8_t lead_off;
	/* STATUS flags consumed by the interrupt handler, not yet read by the app. */
	uint32_t status_cache;
#ifdef CONFIG_SENSOR_MAX30003_TRIGGER
	const struct device *dev;
	struct gpio_callback gpio_cb;
	struct k_work_delayable work;
	uint32_t trig_enable;  /* STATUS bits with a trigger handler */
	uint32_t level_masked; /* level bits masked until the condition clears */
	/*
	 * Edge-type events (SAMP, EINT, RRINT, EOVF) seen by any STATUS read and
	 * not yet dispatched. Reading STATUS clears them in the chip, so a read
	 * by max30003_read_status() or sample_fetch() must not lose them.
	 */
	uint32_t trig_pending;
	sensor_trigger_handler_t handler[7];
	const struct sensor_trigger *trigger[7];
	/* Time of the last INTB edge (k_uptime_ticks based). */
	uint64_t int_timestamp_ns;
#ifdef CONFIG_SENSOR_MAX30003_STREAM
	/* Pending sensor_stream() request and the STATUS bits it uses. */
	struct rtio_iodev_sqe *stream_sqe;
	uint32_t stream_enable;
	enum sensor_stream_data_opt wm_opt;
#endif
#endif
};

int max30003_reg_read(const struct device *dev, uint8_t reg, uint32_t *val);
int max30003_reg_write(const struct device *dev, uint8_t reg, uint32_t val);
int max30003_handle_overflow(const struct device *dev);
/*
 * Read samples from the FIFO (signed counts, optional MAX30003_FLAG_* per
 * sample). Returns the number read. Caller holds the lock.
 */
int max30003_fifo_read_locked(const struct device *dev, int32_t *samples, uint8_t *flags,
			      size_t max_samples, bool *overflow);
/* Empty the FIFO and restart conversions. Caller holds the lock. */
int max30003_fifo_flush_locked(const struct device *dev);
/* Read RTOR and update the R-to-R result. Caller holds the lock. */
int max30003_update_rr_locked(const struct device *dev);

/* Drain the FIFO keeping the newest sample, read STATUS. Caller holds the lock. */
int max30003_fetch_locked(const struct device *dev);

#ifdef CONFIG_SENSOR_ASYNC_API
void max30003_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);
int max30003_get_decoder(const struct device *dev, const struct sensor_decoder_api **decoder);
#endif

#ifdef CONFIG_SENSOR_MAX30003_STREAM
void max30003_submit_stream(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe);
/* Complete the pending stream request for these STATUS events (EINT, EOVF). */
void max30003_stream_irq(const struct device *dev, uint32_t events);
/* Schedule the interrupt work now if INTB is already active. */
void max30003_trigger_kick(const struct device *dev);
#endif

#ifdef CONFIG_SENSOR_MAX30003_TRIGGER
int max30003_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			 sensor_trigger_handler_t handler);
int max30003_init_interrupt(const struct device *dev);
/* Rewrite EN_INT from the trigger state. Caller holds the lock. */
int max30003_write_int_enable_locked(const struct device *dev);
/* Keep the trigger events of a STATUS value read outside the work handler. */
void max30003_note_status_locked(const struct device *dev, uint32_t status);
/* Drop undispatched events (acquisition restarted). Caller holds the lock. */
void max30003_clear_pending_locked(const struct device *dev);
#else
static inline void max30003_note_status_locked(const struct device *dev, uint32_t status)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(status);
}

static inline void max30003_clear_pending_locked(const struct device *dev)
{
	ARG_UNUSED(dev);
}
#endif

#endif /* ZEPHYR_DRIVERS_SENSOR_ADI_MAX30003_H_ */
