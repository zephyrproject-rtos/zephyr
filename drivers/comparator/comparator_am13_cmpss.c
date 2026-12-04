/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am13_cmpss_comparator

#include <errno.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/comparator.h>
#include <zephyr/irq.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* CMPSS_LITE register offsets, all registers are 16 bits wide */
#define CMPSS_COMPCTL          0x00U
#define CMPSS_COMPSTS          0x04U
#define CMPSS_COMPSTSCLR       0x06U
#define CMPSS_COMPDACHCTL      0x08U
#define CMPSS_DACHVALS         0x0CU
#define CMPSS_DACHVALA         0x0EU
#define CMPSS_DACLVALS         0x24U
#define CMPSS_DACLVALA         0x26U
#define CMPSS_CTRIPLFILCTL     0x2CU
#define CMPSS_CTRIPLFILCLKCTL  0x2EU
#define CMPSS_CTRIPHFILCTL     0x30U
#define CMPSS_CTRIPHFILCLKCTL  0x32U
#define CMPSS_COMPDACLCTL      0x48U
#define CMPSS_CTRIPLFILCLKCTL2 0x6EU
#define CMPSS_CTRIPHFILCLKCTL2 0x72U

/* COMPCTL, bit fields of the high comparator, the low one is shifted by 8 */
#define CMPSS_COMPCTL_COMPDACE    BIT(15)
#define CMPSS_COMPCTL_ASYNCEN     BIT(6)
#define CMPSS_COMPCTL_CTRIPOUTSEL GENMASK(5, 4)
#define CMPSS_COMPCTL_CTRIPSEL    GENMASK(3, 2)
#define CMPSS_COMPCTL_INV         BIT(1)
#define CMPSS_COMPCTL_SOURCE      BIT(0)
#define CMPSS_COMPCTL_LOW_SHIFT   8U

/* COMPSTS, bit fields of the high comparator, the low one is shifted by 8 */
#define CMPSS_COMPSTS_LATCH     BIT(1)
#define CMPSS_COMPSTS_STS       BIT(0)
#define CMPSS_COMPSTS_LOW_SHIFT 8U

/* COMPSTSCLR, bit fields of the high comparator, the low one is shifted by 8 */
#define CMPSS_COMPSTSCLR_SYNCCLREN BIT(2)
#define CMPSS_COMPSTSCLR_LATCHCLR  BIT(1)
#define CMPSS_COMPSTSCLR_LOW_SHIFT 8U

/* COMPDACxCTL */
#define CMPSS_COMPDACCTL_RAMPSOURCE GENMASK(4, 1)

/* CTRIPxFILCTL */
#define CMPSS_FILCTL_FILINIT   BIT(15)
#define CMPSS_FILCTL_THRESH    GENMASK(14, 9)
#define CMPSS_FILCTL_SAMPWIN   GENMASK(8, 3)
#define CMPSS_FILCTL_FILTINSEL GENMASK(2, 0)

/* CTRIPxFILCLKCTL2 */
#define CMPSS_FILCLKCTL2_PRESCALEU GENMASK(7, 0)

#define CMPSS_HIGH 0U
#define CMPSS_LOW  1U

struct comparator_am13_cmpss_config {
	DEVICE_MMIO_ROM;
	uint32_t filter_prescale;
	uint16_t dac_value;
	uint8_t comp;
	uint8_t ctrip_sel;
	uint8_t ctripout_sel;
	uint8_t filter_sampwin;
	uint8_t filter_thresh;
	uint8_t filter_input;
	uint8_t sync_source;
	bool pin_source;
	bool invert;
	bool async_path;
	bool latch_clear_on_sync;
};

struct comparator_am13_cmpss_data {
	DEVICE_MMIO_RAM;
	enum comparator_trigger trigger;
	bool high_reported;
};

static inline bool cmpss_is_low(const struct comparator_am13_cmpss_config *config)
{
	return config->comp == CMPSS_LOW;
}

/* read-modify-write of a register shared by both comparators of the module */
static void cmpss_update16(mm_reg_t reg, uint16_t mask, uint16_t val)
{
	unsigned int key = irq_lock();

	sys_write16((sys_read16(reg) & ~mask) | (val & mask), reg);
	irq_unlock(key);
}

static mm_reg_t cmpss_dacvals(const struct device *dev)
{
	const struct comparator_am13_cmpss_config *config = dev->config;

	return DEVICE_MMIO_GET(dev) + (cmpss_is_low(config) ? CMPSS_DACLVALS : CMPSS_DACHVALS);
}

static int cmpss_get_latch(const struct device *dev)
{
	const struct comparator_am13_cmpss_config *config = dev->config;
	const mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint16_t sts = sys_read16(base + CMPSS_COMPSTS);
	uint8_t shift = cmpss_is_low(config) ? CMPSS_COMPSTS_LOW_SHIFT : 0U;

	return ((sts >> shift) & CMPSS_COMPSTS_LATCH) != 0U ? 1 : 0;
}

static void cmpss_clear_latch(const struct device *dev)
{
	const struct comparator_am13_cmpss_config *config = dev->config;
	const mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint8_t shift = cmpss_is_low(config) ? CMPSS_COMPSTSCLR_LOW_SHIFT : 0U;

	/* the read-modify-write keeps SYNCCLREN */
	cmpss_update16(base + CMPSS_COMPSTSCLR, CMPSS_COMPSTSCLR_LATCHCLR << shift,
		       CMPSS_COMPSTSCLR_LATCHCLR << shift);
}

static int comparator_am13_cmpss_get_output(const struct device *dev)
{
	const struct comparator_am13_cmpss_config *config = dev->config;
	const mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint16_t sts = sys_read16(base + CMPSS_COMPSTS);
	uint8_t shift = cmpss_is_low(config) ? CMPSS_COMPSTS_LOW_SHIFT : 0U;

	return ((sts >> shift) & CMPSS_COMPSTS_STS) != 0U ? 1 : 0;
}

static int comparator_am13_cmpss_set_trigger(const struct device *dev,
					     enum comparator_trigger trigger)
{
	struct comparator_am13_cmpss_data *data = dev->data;

	if ((trigger != COMPARATOR_TRIGGER_NONE) && (trigger != COMPARATOR_TRIGGER_RISING_EDGE)) {
		return -ENOTSUP;
	}

	if (trigger == COMPARATOR_TRIGGER_RISING_EDGE) {
		/* clear older events */
		cmpss_clear_latch(dev);
		data->high_reported = comparator_am13_cmpss_get_output(dev) == 1;
	}

	data->trigger = trigger;

	return 0;
}

static int comparator_am13_cmpss_set_trigger_callback(const struct device *dev,
						      comparator_callback_t callback,
						      void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	return (callback == NULL) ? 0 : -ENOTSUP;
}

static int comparator_am13_cmpss_trigger_is_pending(const struct device *dev)
{
	struct comparator_am13_cmpss_data *data = dev->data;
	bool reported;

	if (data->trigger == COMPARATOR_TRIGGER_NONE) {
		return 0;
	}

	if (cmpss_get_latch(dev) == 0) {
		data->high_reported = false;
		return 0;
	}

	cmpss_clear_latch(dev);

	reported = data->high_reported;
	data->high_reported = comparator_am13_cmpss_get_output(dev) == 1;
	return reported ? 0 : 1;
}

static void comparator_am13_cmpss_configure(const struct device *dev)
{
	const struct comparator_am13_cmpss_config *config = dev->config;
	const mm_reg_t base = DEVICE_MMIO_GET(dev);
	const bool low = cmpss_is_low(config);
	const uint8_t shift = low ? CMPSS_COMPCTL_LOW_SHIFT : 0U;
	const mm_reg_t filctl = base + (low ? CMPSS_CTRIPLFILCTL : CMPSS_CTRIPHFILCTL);
	const mm_reg_t filclk = base + (low ? CMPSS_CTRIPLFILCLKCTL : CMPSS_CTRIPHFILCLKCTL);
	const mm_reg_t filclk2 = base + (low ? CMPSS_CTRIPLFILCLKCTL2 : CMPSS_CTRIPHFILCLKCTL2);
	const mm_reg_t dacctl = base + (low ? CMPSS_COMPDACLCTL : CMPSS_COMPDACHCTL);
	const uint16_t en_mask = (CMPSS_COMPCTL_ASYNCEN | CMPSS_COMPCTL_INV | CMPSS_COMPCTL_SOURCE)
				 << shift;
	const uint16_t route_mask = (CMPSS_COMPCTL_CTRIPSEL | CMPSS_COMPCTL_CTRIPOUTSEL) << shift;
	uint16_t compctl = CMPSS_COMPCTL_COMPDACE;
	uint16_t syncclr;
	uint16_t fil;

	/* DAC sync source */
	cmpss_update16(dacctl, CMPSS_COMPDACCTL_RAMPSOURCE,
		       FIELD_PREP(CMPSS_COMPDACCTL_RAMPSOURCE, config->sync_source));

	/* a pin input does not use the DAC */
	if (!config->pin_source) {
		sys_write16(config->dac_value, cmpss_dacvals(dev));
	} else {
		compctl |= CMPSS_COMPCTL_SOURCE << shift;
	}
	if (config->invert) {
		compctl |= CMPSS_COMPCTL_INV << shift;
	}
	if (config->async_path) {
		compctl |= CMPSS_COMPCTL_ASYNCEN << shift;
	}
	cmpss_update16(base + CMPSS_COMPCTL, CMPSS_COMPCTL_COMPDACE | en_mask | route_mask,
		       compctl);

	/* filter initialization sequence */
	fil = FIELD_PREP(CMPSS_FILCTL_THRESH, config->filter_thresh) |
	      FIELD_PREP(CMPSS_FILCTL_SAMPWIN, config->filter_sampwin) |
	      FIELD_PREP(CMPSS_FILCTL_FILTINSEL, config->filter_input);
	sys_write16(config->filter_prescale & 0xFFFFU, filclk);
	sys_write16(FIELD_PREP(CMPSS_FILCLKCTL2_PRESCALEU, config->filter_prescale >> 16), filclk2);
	sys_write16(fil, filctl);
	sys_write16(fil | CMPSS_FILCTL_FILINIT, filctl);

	syncclr = CMPSS_COMPSTSCLR_SYNCCLREN << (low ? CMPSS_COMPSTSCLR_LOW_SHIFT : 0U);
	cmpss_update16(base + CMPSS_COMPSTSCLR, syncclr,
		       config->latch_clear_on_sync ? syncclr : 0U);
	cmpss_clear_latch(dev);

	cmpss_update16(base + CMPSS_COMPCTL, route_mask,
		       (FIELD_PREP(CMPSS_COMPCTL_CTRIPSEL, config->ctrip_sel) |
			FIELD_PREP(CMPSS_COMPCTL_CTRIPOUTSEL, config->ctripout_sel))
			       << shift);
}

static int comparator_am13_cmpss_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	comparator_am13_cmpss_configure(dev);

	return 0;
}

static DEVICE_API(comparator, comparator_am13_cmpss_api) = {
	.get_output = comparator_am13_cmpss_get_output,
	.set_trigger = comparator_am13_cmpss_set_trigger,
	.set_trigger_callback = comparator_am13_cmpss_set_trigger_callback,
	.trigger_is_pending = comparator_am13_cmpss_trigger_is_pending,
};

#define CMPSS_PARENT(n) DT_INST_PARENT(n)

#define COMPARATOR_AM13_CMPSS_DEFINE(n)                                                            \
	BUILD_ASSERT((DT_INST_PROP(n, ti_filter_samples) == 1 &&                                   \
		      DT_INST_PROP(n, ti_filter_threshold) == 1) ||                                \
			     (DT_INST_PROP(n, ti_filter_threshold) - 1 >                           \
				      (DT_INST_PROP(n, ti_filter_samples) - 1) / 2 &&              \
			      DT_INST_PROP(n, ti_filter_threshold) <=                              \
				      DT_INST_PROP(n, ti_filter_samples)),                         \
		     "ti,filter-threshold must be more than half of ti,filter-samples and not "    \
		     "more than ti,filter-samples");                                               \
                                                                                                   \
	static const struct comparator_am13_cmpss_config comparator_am13_cmpss_config_##n = {      \
		DEVICE_MMIO_ROM_INIT(CMPSS_PARENT(n)),                                             \
		.filter_prescale = DT_INST_PROP(n, ti_filter_clock_divider) - 1,                   \
		.dac_value = DT_INST_PROP(n, ti_reference_level) - 1,                              \
		.comp = DT_INST_REG_ADDR(n),                                                       \
		.ctrip_sel = DT_INST_ENUM_IDX(n, ti_ctrip_source),                                 \
		.ctripout_sel = DT_INST_ENUM_IDX(n, ti_ctripout_source),                           \
		.filter_sampwin = DT_INST_PROP(n, ti_filter_samples) - 1,                          \
		.filter_thresh = DT_INST_PROP(n, ti_filter_threshold) - 1,                         \
		.filter_input = DT_INST_PROP_OR(n, ti_filter_external_input, 0),                   \
		.sync_source = DT_INST_PROP(n, ti_pwm_sync_source),                                \
		.pin_source = DT_INST_ENUM_HAS_VALUE(n, ti_negative_input, pin),                   \
		.invert = DT_INST_PROP(n, ti_invert_output),                                       \
		.async_path = DT_INST_PROP(n, ti_async_path),                                      \
		.latch_clear_on_sync = DT_INST_PROP(n, ti_latch_clear_on_sync),                    \
	};                                                                                         \
                                                                                                   \
	static struct comparator_am13_cmpss_data comparator_am13_cmpss_data_##n;                   \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, comparator_am13_cmpss_init, NULL,                                 \
			      &comparator_am13_cmpss_data_##n, &comparator_am13_cmpss_config_##n,  \
			      POST_KERNEL, CONFIG_COMPARATOR_INIT_PRIORITY,                        \
			      &comparator_am13_cmpss_api);

DT_INST_FOREACH_STATUS_OKAY(COMPARATOR_AM13_CMPSS_DEFINE)
