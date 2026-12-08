/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief HPPASS SAR ADC driver for PSoC C3.
 *
 * 12-bit fixed resolution ADC, software-triggered via FW pulse.  Uses Group 0
 * for all reads.  Async mode completes via SAR result interrupt.
 *
 * HPPASS is shared across multiple Infineon device families. The TRM
 * citations throughout this file refer to the PSOC Control C3 Mainline
 * documentation:
 *   - <em>PSOC Control C3 Mainline Architecture TRM</em>, 002-39348
 *     (§27.2.2 SAR ADC)
 *   - <em>PSOC Control C3 Mainline Registers TRM</em>, 002-39445
 *     (HPPASS_SAR_*)
 *
 * MCPASS v3 (PSC3M6) offsets and field positions come from the vendor headers
 * cyip_hppass_v3.h and cy_hppass_sar.h.
 */

#define DT_DRV_COMPAT infineon_hppass_sar_adc

#include <zephyr/drivers/adc.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/irq.h>
#include <zephyr/dt-bindings/adc/infineon-hppass-sar.h>

#include <infineon_hppass.h>
#include <zephyr/drivers/adc/infineon_hppass_sar.h>
#include "cy_hppass_sar.h"
#include "adc_common.h"

/* The channel count is the one PDL constant that tracks the revision. */
BUILD_ASSERT(IS_ENABLED(CONFIG_ADC_INFINEON_HPPASS_SAR_V3) == (CY_HPPASS_SAR_CHAN_NUM == 36U),
	     "SAR compatible does not match the device's MCPASS revision");

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_context.h"

#define IFX_HPPASS_SAR_ADC_RESOLUTION (12u)

LOG_MODULE_REGISTER(ifx_hppass_sar_adc, CONFIG_ADC_LOG_LEVEL);

/**
 * @brief HPPASS Configuration Structure
 *
 * Default arg for the Cy_HPPASS_SAR_Init() call.  Per-channel programming goes through
 * SAR_CHAN_CFG, SAMP_GAIN, and RESULT_MASK directly.  Unsupported fields (sampTime, fir, fifo,
 * limit, chan/grp, lowSupply, chanId, holdCount) are set to PDL-recommended values.
 */
const cy_stc_hppass_sar_t ifx_hppass_sar_pdl_cfg_struct_default = {
	.vref = CY_HPPASS_SAR_VREF_EXT,
	.lowSupply = false,
	.offsetCal = false,
	.linearCal = false,
	.gainCal = false,
	.chanId = false,
	.aroute = true,
	.dirSampEnMsk = 0,
	.muxSampEnMsk = 0,
	.holdCount = 29U,
	.dirSampGain = {
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
		},
	.muxSampGain = {
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
			CY_HPPASS_SAR_SAMP_GAIN_1,
		},
	.sampTime = {
			32U,
			32U,
			32U,
		},
	.chan = {
			NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
			NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
			NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
		},
	.grp = {
			NULL,
			NULL,
			NULL,
			NULL,
			NULL,
			NULL,
			NULL,
			NULL,
		},
	.limit = {
			NULL,
			NULL,
			NULL,
			NULL,
			NULL,
			NULL,
			NULL,
			NULL,
		},
	.muxMode = {
			CY_HPPASS_SAR_MUX_SEQ,
			CY_HPPASS_SAR_MUX_SEQ,
			CY_HPPASS_SAR_MUX_SEQ,
			CY_HPPASS_SAR_MUX_SEQ,
		},
	.fir = {
			NULL,
			NULL,
		},
	.fifo = NULL,
};

/* Mux samplers take four inputs each on v1 and six on v3. */
#define HPPASS_SAR_ADC_MAX_CHANNELS       CY_HPPASS_SAR_CHAN_NUM
#define DIRECT_CHANNEL_CNT                CY_HPPASS_SAR_DIR_SAMP_NUM
#define MUXED_CHANNELS_PER_SAMPLER \
	((CY_HPPASS_SAR_CHAN_NUM - CY_HPPASS_SAR_DIR_SAMP_NUM) / CY_HPPASS_SAR_MUX_SAMP_NUM)
#define IFX_HPPASS_SAR_SAMPLER_GAIN_MSK   0x03
#define IFX_HPPASS_SAR_SAMPLER_GAIN_WIDTH 2

/* Total FIFO storage shared by the 1, 2 or 4 buffers (Arch TRM §27.2.2.7). */
#define IFX_HPPASS_SAR_FIFO_WORDS 32U

/* fifo_status is FIFO_INTR_MASKED passed through unchanged. */
BUILD_ASSERT(ADC_IFX_HPPASS_SAR_FIFO_STATUS(0) == CY_HPPASS_INTR_FIFO_0_LEVEL);
BUILD_ASSERT(ADC_IFX_HPPASS_SAR_FIFO_STATUS(3) == CY_HPPASS_INTR_FIFO_3_LEVEL);

/* Taps are Q1.15 with 1/2^15 resolution, so 32768 is 1.0, and the 16-bit result
 * overflows once they sum to 8 (Regs TRM §20.1.40).
 */
#define IFX_HPPASS_SAR_FIR_UNITY_GAIN 32768
#define IFX_HPPASS_SAR_FIR_GAIN_LIMIT (8 * IFX_HPPASS_SAR_FIR_UNITY_GAIN)

/* channel_id is a 5-bit field and adc_sequence.channels a 32-bit mask. */
#define IFX_HPPASS_SAR_ADC_API_MAX_CHANNELS 32
#define IFX_HPPASS_SAR_USABLE_CHANNELS                                                             \
	MIN(HPPASS_SAR_ADC_MAX_CHANNELS, IFX_HPPASS_SAR_ADC_API_MAX_CHANNELS)

/* Usable-channel mask, OR'd into CFG_RESULT_MASK (Regs TRM §20.1.18). */
#define IFX_HPPASS_SAR_CHAN_MSK            GENMASK(IFX_HPPASS_SAR_USABLE_CHANNELS - 1, 0)

#if defined(CONFIG_ADC_INFINEON_HPPASS_SAR_V3)
/* Channels 30 and 31 are real inputs on v3, so a filter has no channel number there. */
#define IFX_HPPASS_SAR_FIR_MSK 0U

/* v3 moved the FIR bits to RESULT_UPDATED_2 but kept them at [31:30]. */
BUILD_ASSERT(CY_HPPASS_SAR_FIR_0_MSK_2 == CY_HPPASS_SAR_FIR_0_MSK);
BUILD_ASSERT(CY_HPPASS_SAR_FIR_1_MSK_2 == CY_HPPASS_SAR_FIR_1_MSK);
#else
/* v1 reports the filters in RESULT_UPDATED[31:30], so they read as channels 30 and 31. */
#define IFX_HPPASS_SAR_FIR_MSK (CY_HPPASS_SAR_FIR_0_MSK | CY_HPPASS_SAR_FIR_1_MSK)
#endif

/* Channel 30/31 bits of a sequence as filter 0/1 bits. */
#define IFX_HPPASS_SAR_FIR_SEL(channels)                                                           \
	((uint8_t)(((channels) & IFX_HPPASS_SAR_FIR_MSK) >> CY_HPPASS_SAR_FIR_0_IDX))

/* Per-channel arrays cover every SAR channel and the FIR pseudo-channels 30/31. */
#define IFX_HPPASS_SAR_CHAN_SLOTS MAX(CY_HPPASS_SAR_CHAN_NUM, CY_HPPASS_SAR_FIR_1_IDX + 1U)

/* SAMPLE_TIME is 10-bit and the aperture is the field plus one (Regs TRM §20.1.10). */
#define IFX_HPPASS_SAR_SAMP_TIME_MAX 1024

/* Aperture for a group that asks for none; a muxed input needs it to settle. */
#define IFX_HPPASS_SAR_SAMP_TIME_DEFAULT 32

/* The PDL leaves this many simultaneous samplers uncompensated (cy_hppass_sar.c). */
#define IFX_HPPASS_SAR_CROSSTALK_MIN_SAMPLERS 4

/*
 * SAR controller register offsets relative to the SAR controller reg
 * region (HPPASS_SAR_Type), wired in via cfg->ctrl_base.  The FwGen
 * HPPASS_SAR_*() accessor macros key off the parent HPPASS base and
 * re-add the SAR controller offset, so they cannot address this region
 * directly; access it with sys_read32()/sys_write32() instead.
 */
#define IFX_HPPASS_SAR_SEQ_ENTRY(grp)     (0x100U + (grp) * 4U) /* SAR.SEQ_ENTRY[grp] */
#define IFX_HPPASS_SAR_SAMP_GAIN          0x408U                /* SAR.CFG.SAMP_GAIN */
#define IFX_HPPASS_SAR_CHAN_RESULT(ch)    (0x510U + (ch) * 4U)  /* SAR.CFG.CHAN_RESULT[ch] */
#define IFX_HPPASS_SAR_RESULT_INTR        0x600U                /* SAR.CFG.SAR_RESULT_INTR */
#define IFX_HPPASS_SAR_RESULT_INTR_MASK   0x608U                /* SAR.CFG.SAR_RESULT_INTR_MASK */
#define IFX_HPPASS_SAR_RESULT_INTR_MASKED 0x60CU                /* SAR.CFG.SAR_RESULT_INTR_MASKED */

#if defined(CONFIG_ADC_INFINEON_HPPASS_SAR_V3)
/* v3 drops the padding before CHAN_CFG[] and grows CHAN_RESULT[] to 36 entries. */
#define IFX_HPPASS_SAR_SEQ_ENTRY_2(grp) (0x120U + (grp) * 4U) /* SAR.SEQ_ENTRY_2[grp] */
#define IFX_HPPASS_SAR_CHAN_CFG(ch)     (0x420U + (ch) * 4U)  /* SAR.CFG.CHAN_CFG[ch] */
#define IFX_HPPASS_SAR_RESULT_MASK      0x5A8U                /* SAR.CFG.RESULT_MASK */
#define IFX_HPPASS_SAR_RESULT_UPDATED   0x5B0U                /* SAR.CFG.RESULT_UPDATED */
#else
#define IFX_HPPASS_SAR_CHAN_CFG(ch)   (0x430U + (ch) * 4U) /* SAR.CFG.CHAN_CFG[ch] */
#define IFX_HPPASS_SAR_RESULT_MASK    0x590U               /* SAR.CFG.RESULT_MASK */
#define IFX_HPPASS_SAR_RESULT_UPDATED 0x594U               /* SAR.CFG.RESULT_UPDATED */
#endif

#if defined(CONFIG_ADC_INFINEON_HPPASS_SAR_V3)
/* v3 keeps the FIR result bits in the _2 registers. */
#define IFX_HPPASS_SAR_FIR_CFG(n)         (0x418U + (n) * 4U)    /* SAR.CFG.FIR_CFG[n] */
#define IFX_HPPASS_SAR_FIR_RESULT(n)      (0x5A0U + (n) * 4U)    /* SAR.CFG.FIR_RESULT[n] */
#define IFX_HPPASS_SAR_FIR_RESULT_MASK    0x5ACU                 /* SAR.CFG.RESULT_MASK_2 */
#define IFX_HPPASS_SAR_FIR_RESULT_UPDATED 0x5B4U                 /* SAR.CFG.RESULT_UPDATED_2 */
#define IFX_HPPASS_SAR_FIR_COEFS(n)       (0xC00U + (n) * 0x80U) /* SAR.FIR[n].FIR_COEFS */
#else
#define IFX_HPPASS_SAR_FIR_CFG(n)         (0x420U + (n) * 4U) /* SAR.CFG.FIR_CFG[n] */
#define IFX_HPPASS_SAR_FIR_RESULT(n)      (0x580U + (n) * 4U) /* SAR.CFG.FIR_RESULT[n] */
#define IFX_HPPASS_SAR_FIR_RESULT_MASK    IFX_HPPASS_SAR_RESULT_MASK
#define IFX_HPPASS_SAR_FIR_RESULT_UPDATED IFX_HPPASS_SAR_RESULT_UPDATED
#define IFX_HPPASS_SAR_FIR_COEFS(n)       (0x800U + (n) * 0x80U) /* SAR.FIR[n].FIR_COEFS */
#endif

/* FIFO registers live in the HPPASS MMIO block and are offsets from the parent base */
#define IFX_HPPASS_MMIO_FIFO_INTR_MASK   0x000F0020U              /* MMIO.FIFO_INTR_MASK */
#define IFX_HPPASS_MMIO_FIFO_INTR_MASKED 0x000F0030U              /* MMIO.FIFO_INTR_MASKED */
#define IFX_HPPASS_MMIO_FIFO_CFG         0x000F0100U              /* MMIO.FIFO.CFG */
#define IFX_HPPASS_MMIO_FIFO_LEVEL(n)    (0x000F0110U + (n) * 4U) /* MMIO.FIFO.LEVEL[n] */
#define IFX_HPPASS_MMIO_FIFO_RD_DATA(n)  (0x000F0130U + (n) * 4U) /* MMIO.FIFO.RD_DATA[n] */
#define IFX_HPPASS_MMIO_FIFO_USED(n)     (0x000F0150U + (n) * 4U) /* MMIO.FIFO.USED[n] */

#define IFX_HPPASS_FIFO_RD_RESULT  GENMASK(15, 0)
#if defined(CONFIG_ADC_INFINEON_HPPASS_SAR_V3)
/* v3 widens the channel tag to 6 bits but the PDL still reads only 5 */
#define IFX_HPPASS_FIFO_RD_CHAN_ID GENMASK(21, 16)
#else
#define IFX_HPPASS_FIFO_RD_CHAN_ID GENMASK(20, 16)
#endif

/*
 * Field masks for SAR registers written as multi-field aggregates.
 * Values are composed with FIELD_PREP(); PSC3 runs little-endian (CFGEND=0).
 */

/* SEQ_ENTRY0: per-group sampler enables, mux select (Regs TRM 002-39445 §20.1.5). */
#define IFX_HPPASS_SAR_SEQ_DIRECT_SAMPLER_EN GENMASK(11, 0)  /* per direct sampler */
#define IFX_HPPASS_SAR_SEQ_MUXED_SAMPLER_EN  GENMASK(15, 12) /* per mux sampler */

#if defined(CONFIG_ADC_INFINEON_HPPASS_SAR_V3)
/* Widening the mux selects to 3 bits pushed trigger and timing into SEQ_ENTRY_2. */
#define IFX_HPPASS_SAR_SEQ_MUX0_SEL       GENMASK(18, 16) /* mux 0 channel select */
#define IFX_HPPASS_SAR_SEQ_MUX1_SEL       GENMASK(21, 19) /* mux 1 channel select */
#define IFX_HPPASS_SAR_SEQ_MUX2_SEL       GENMASK(24, 22) /* mux 2 channel select */
#define IFX_HPPASS_SAR_SEQ_MUX3_SEL       GENMASK(27, 25) /* mux 3 channel select */
#define IFX_HPPASS_SAR_SEQ_ENTRY_2_TR_SEL GENMASK(27, 23) /* trigger source, SEQ_ENTRY_2 */
#else
#define IFX_HPPASS_SAR_SEQ_MUX0_SEL          GENMASK(17, 16) /* mux 0 channel select */
#define IFX_HPPASS_SAR_SEQ_MUX1_SEL          GENMASK(19, 18) /* mux 1 channel select */
#define IFX_HPPASS_SAR_SEQ_MUX2_SEL          GENMASK(21, 20) /* mux 2 channel select */
#define IFX_HPPASS_SAR_SEQ_MUX3_SEL          GENMASK(23, 22) /* mux 3 channel select */
#define IFX_HPPASS_SAR_SEQ_TR_SEL            GENMASK(27, 24) /* trigger source */
#endif

/* v3 keeps these in SEQ_ENTRY_2 instead of SEQ_ENTRY. */
#define IFX_HPPASS_SAR_SEQ_SAMP_TIME_SEL     GENMASK(29, 28) /* sample-time gen */
#define IFX_HPPASS_SAR_SEQ_PRIORITY          BIT(30)         /* group priority */
#define IFX_HPPASS_SAR_SEQ_CONT              BIT(31)         /* continuous conversion */

/* CFG_CHAN_CFG0: per-channel differential/signed/range/avg/FIFO (Regs TRM 002-39445 §20.1.12). */
#define IFX_HPPASS_SAR_CHAN_CFG_DIFFERENTIAL BIT(0)          /* differential input mode */
#define IFX_HPPASS_SAR_CHAN_CFG_IS_SIGNED    BIT(1)          /* signed result format */
#define IFX_HPPASS_SAR_CHAN_CFG_RIGHT_ALIGN  BIT(2)          /* v3 only; reserved on v1 */
#define IFX_HPPASS_SAR_CHAN_CFG_RANGE_SEL    GENMASK(23, 20) /* input range select */
#define IFX_HPPASS_SAR_CHAN_CFG_AVG_SEL      GENMASK(26, 24) /* averaging select */
#define IFX_HPPASS_SAR_CHAN_CFG_FIFO_SEL     GENMASK(30, 28) /* result FIFO select */

/* Per-group done bits in SAR_RESULT_INTR.ENTRY_DONE, bits [7:0] (Regs TRM §20.1.26). */
#define IFX_HPPASS_SAR_INTR_RESULT_GROUP(n) BIT(HPPASS_SAR_CFG_SAR_RESULT_INTR_ENTRY_DONE_Pos + (n))

/* FIFO_OVERFLOW and FIFO_UNDERFLOW bits of the buffers in buf_msk (Regs TRM §20.1.96). */
#define IFX_HPPASS_SAR_FIFO_ERR_BITS(buf_msk)                                                      \
	(FIELD_PREP(IFX_HPPASS_INTR_FIFO_OVERFLOW, (buf_msk)) |                                    \
	 FIELD_PREP(IFX_HPPASS_INTR_FIFO_UNDERFLOW, (buf_msk)))

struct ifx_hppass_sar_grp_cfg {
	uint32_t channels;
	uint8_t trigger;
	/* Extra sampling aperture in SAR clock cycles, 0 for immediate hold. */
	uint16_t samp_time_cycles;
	bool declared;
};

/*
 * Configuration and data structures
 */
struct ifx_hppass_sar_fifo_config {
	cy_en_hppass_fifo_mode_t mode;
	uint8_t num_buffers;
	uint8_t depth;
	uint8_t levels[CY_HPPASS_FIFO_NUM];
	uint8_t watermark_mask;
};

struct ifx_hppass_sar_fir_config {
	uint8_t input_channel;
	int16_t coef[CY_HPPASS_FIR_TAP_NUM];
	uint8_t fifo_sel;
	/* Hold the output until all 16 taps have filled (Arch TRM §27.2.2.6). */
	bool wait_tap_init;
	bool result_interrupt;
	bool declared;
};

struct ifx_hppass_sar_adc_config {
	const struct device *mfd;
	/*
	 * SAR controller register base (HPPASS_SAR).  All direct register
	 * access in this driver goes through here.  Calibration registers
	 * (HPPASS_SARADC) are owned by the HPPASS MFD parent.
	 */
	mem_addr_t ctrl_base;
	mem_addr_t hppass_base;
	void (*irq_func)(void);
	uint16_t dir_samp_en_mask;
	uint16_t mux_samp_en_mask;
	uint32_t channel_mask;
	bool vref_internal_source;
	bool gain_cal;
	bool offset_cal;
	bool linear_cal;
	struct ifx_hppass_sar_grp_cfg groups[CY_HPPASS_SAR_GRP_NUM];
	uint8_t num_groups;
	bool fifo_enabled;
	bool fifo_irq_present;
	bool fifo_chan_id;
	struct ifx_hppass_sar_fifo_config fifo;
	uint8_t chan_fifo_sel[IFX_HPPASS_SAR_CHAN_SLOTS];
	struct ifx_hppass_sar_fir_config fir[CY_HPPASS_FIR_NUM];
};

/**
 * @brief HPPASS SAR ADC device data
 */
struct ifx_hppass_sar_adc_data {
	struct adc_context ctx;
	const struct device *dev;
	uint32_t enabled_channels;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
	uint8_t grp_samp_sel[CY_HPPASS_SAR_GRP_NUM];
	uint8_t trig0_grp_msk;
	uint16_t samp_slot_cycles[CY_HPPASS_SAR_SAMP_TIME_NUM];
	uint8_t samp_slots_used;
	adc_ifx_hppass_sar_fifo_callback_t fifo_callback;
	void *fifo_callback_user_data;
	struct ifx_hppass_event_callback fifo_err_cb;
	adc_ifx_hppass_sar_fir_callback_t fir_callback;
	void *fir_callback_user_data;
	int16_t fir_result_cache[CY_HPPASS_FIR_NUM];
	/* Bit n is filter n, not the [31:30] layout of the result registers. */
	uint8_t fir_valid_mask;
	uint8_t fir_generic_mask;
	bool conversion_pending;
#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
	/* Shadow of SAR SAMP_GAIN; SAR_Init() does not restore it, replayed on
	 * S2RAM warm boot (regular DeepSleep retains it).
	 */
	uint32_t samp_gain;
	int16_t fir_coef[CY_HPPASS_FIR_NUM][CY_HPPASS_FIR_TAP_NUM];
#endif
};

/*
 * Channels past the direct samplers sit behind the mux samplers: 4 per sampler
 * on v1, 6 on v3.  Bits past channel 31 drop off, which is the ADC API limit.
 */
#define ADC_SAMPLER_CHANNEL_GROUP(n)                                                               \
	((uint32_t)(BIT_MASK(MUXED_CHANNELS_PER_SAMPLER)                                           \
		    << (DIRECT_CHANNEL_CNT + (n) * MUXED_CHANNELS_PER_SAMPLER)))
#define ADC_SAMPLER_DIRECT_MASK      0x0FFF

BUILD_ASSERT(IFX_HPPASS_SAR_USABLE_CHANNELS <= 32,
	     "mux sampler group masks are 32-bit; channels above 31 are unreachable");

/**
 * @brief Configure HPPASS SAR ADC group
 *
 * @param channels Bitmask of channels to be enabled in the group
 * @param group Group number to configure (0-7)
 * @param samp_sel Sampling timer selection (cy_en_hppass_sar_samp_time_t)
 *
 * Configure SAR_SEQ_GROUP[group] to fire the requested channels on the next trigger.
 * Each mux sampler can select only one of its inputs; returns -EINVAL if more than
 * one channel per mux group is requested.
 *
 * Cross-talk compensation is left to the caller, since it keys off every group sharing the trigger.
 */
static int ifx_hppass_sar_configure_group(mem_addr_t ctrl_base, uint32_t channels, uint32_t group,
					  uint8_t trigger, uint8_t samp_sel)
{
	uint32_t mux_samp_msk = 0;
	uint32_t mux_sel[CY_HPPASS_SAR_MUX_SAMP_NUM] = {0};

	/* Check that no more than one channel is selected from each muxed group */
	for (uint32_t sampler = 0; sampler < CY_HPPASS_SAR_MUX_SAMP_NUM; sampler++) {
		if (POPCOUNT(channels & ADC_SAMPLER_CHANNEL_GROUP(sampler)) > 1) {
			return -EINVAL;
		}
	}

	/* Determine which muxed samplers are needed and their mux select values. */
	for (int channel_num = DIRECT_CHANNEL_CNT; channel_num < IFX_HPPASS_SAR_USABLE_CHANNELS;
	     channel_num++) {
		if (channels & BIT(channel_num)) {
			int sampler_num =
				(channel_num - DIRECT_CHANNEL_CNT) / MUXED_CHANNELS_PER_SAMPLER;
			int mux_setting =
				(channel_num - DIRECT_CHANNEL_CNT) % MUXED_CHANNELS_PER_SAMPLER;
			mux_samp_msk |= BIT(sampler_num);
			mux_sel[sampler_num] = mux_setting;
		}
	}

	/* Single-shot conversion via SEQ_ENTRY0 (Regs TRM §20.1.5). */
	uint32_t seq_entry_reg = FIELD_PREP(IFX_HPPASS_SAR_SEQ_DIRECT_SAMPLER_EN,
					    channels & ADC_SAMPLER_DIRECT_MASK) |
				 FIELD_PREP(IFX_HPPASS_SAR_SEQ_MUXED_SAMPLER_EN, mux_samp_msk) |
				 FIELD_PREP(IFX_HPPASS_SAR_SEQ_MUX0_SEL, mux_sel[0]) |
				 FIELD_PREP(IFX_HPPASS_SAR_SEQ_MUX1_SEL, mux_sel[1]) |
				 FIELD_PREP(IFX_HPPASS_SAR_SEQ_MUX2_SEL, mux_sel[2]) |
				 FIELD_PREP(IFX_HPPASS_SAR_SEQ_MUX3_SEL, mux_sel[3]);

#if defined(CONFIG_ADC_INFINEON_HPPASS_SAR_V3)
	sys_write32(seq_entry_reg, ctrl_base + IFX_HPPASS_SAR_SEQ_ENTRY(group));
	sys_write32(FIELD_PREP(IFX_HPPASS_SAR_SEQ_ENTRY_2_TR_SEL, trigger) |
		    FIELD_PREP(IFX_HPPASS_SAR_SEQ_SAMP_TIME_SEL, samp_sel),
		    ctrl_base + IFX_HPPASS_SAR_SEQ_ENTRY_2(group));
#else
	sys_write32(seq_entry_reg | FIELD_PREP(IFX_HPPASS_SAR_SEQ_TR_SEL, trigger) |
		    FIELD_PREP(IFX_HPPASS_SAR_SEQ_SAMP_TIME_SEL, samp_sel),
		    ctrl_base + IFX_HPPASS_SAR_SEQ_ENTRY(group));
#endif

	return 0;
}

/**
 * @brief Read results of the specified group of channels
 *
 * @param channels Bitmask of channels to read results for
 * @param data Pointer to ADC data structure
 *
 * Reads all results for the specified channels into the data buffer.
 */
static void ifx_hppass_get_group_results(mem_addr_t ctrl_base, uint32_t channels,
					 struct ifx_hppass_sar_adc_data *data)
{
	if (data->buffer == NULL) {
		LOG_ERR("ADC data buffer is NULL");
		return;
	}

	for (size_t i = 0; i < IFX_HPPASS_SAR_USABLE_CHANNELS; i++) {
		if (channels & BIT(i)) {
			int16_t result =
				(int16_t)sys_read32(ctrl_base + IFX_HPPASS_SAR_CHAN_RESULT(i));
			*data->buffer++ = result;
		}
	}
}

/* The output only stays inside 0..4095 when no tap is negative and they sum to at most one. */
static bool ifx_hppass_sar_fir_fits_channel(const int16_t *coef)
{
	int32_t sum = 0;

	for (uint8_t i = 0; i < CY_HPPASS_FIR_TAP_NUM; i++) {
		if (coef[i] < 0) {
			return false;
		}
		sum += coef[i];
	}

	return sum <= IFX_HPPASS_SAR_FIR_UNITY_GAIN;
}

/**
 * @brief Append the filter outputs requested as channels 30/31
 *
 * Reading a filter does not trigger its input channel; the latest output it has
 * produced is reported as-is.
 */
static int ifx_hppass_get_fir_results(uint32_t channels, struct ifx_hppass_sar_adc_data *data)
{
	const struct ifx_hppass_sar_adc_config *cfg = data->dev->config;
	uint8_t requested = IFX_HPPASS_SAR_FIR_SEL(channels);
	unsigned int key;
	uint32_t status;
	uint8_t updated;

	if (requested == 0U) {
		return 0;
	}

	if ((data->fir_generic_mask & requested) != requested) {
		LOG_ERR("FIR taps exceed the channel range; read it with the vendor API");
		return -ENOTSUP;
	}

	key = irq_lock();

	status = sys_read32(cfg->ctrl_base + IFX_HPPASS_SAR_FIR_RESULT_UPDATED);
	updated = IFX_HPPASS_SAR_FIR_SEL(status) & requested;
	for (uint8_t i = 0; i < CY_HPPASS_FIR_NUM; i++) {
		if ((updated & BIT(i)) != 0U) {
			data->fir_result_cache[i] =
				(int16_t)sys_read32(cfg->ctrl_base + IFX_HPPASS_SAR_FIR_RESULT(i));
			data->fir_valid_mask |= BIT(i);
		}
	}

	if ((data->fir_valid_mask & requested) != requested) {
		irq_unlock(key);
		LOG_DBG("FIR has produced no result yet");
		return -EAGAIN;
	}

	for (uint8_t i = 0; i < CY_HPPASS_FIR_NUM; i++) {
		if ((requested & BIT(i)) != 0U) {
			*data->buffer++ = (uint16_t)data->fir_result_cache[i];
		}
	}

	irq_unlock(key);

	return 0;
}

/**
 * @brief Start ADC conversion
 *
 * @param ctx ADC context
 *
 * The HPPASS SAR ADC uses a grouping functionality to simultaneously sample then convert multiple
 * channels with one trigger input.  All channels in the ADC Sequence are added to a group and a
 * conversion is triggered.
 */
static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct ifx_hppass_sar_adc_data *data =
		CONTAINER_OF(ctx, struct ifx_hppass_sar_adc_data, ctx);
	const struct ifx_hppass_sar_adc_config *cfg = data->dev->config;
	mem_addr_t ctrl_base = cfg->ctrl_base;
	const struct adc_sequence *sequence = &ctx->sequence;
	uint32_t adc_channels = sequence->channels & IFX_HPPASS_SAR_CHAN_MSK;
	uint32_t result_status;
	unsigned int key;
	int ret;

	data->repeat_buffer = data->buffer;
	if (data->buffer == NULL || sequence->buffer_size == 0) {
		adc_context_complete(&data->ctx, -ENOMEM);
		return;
	}

	if (sequence->channels == 0) {
		LOG_ERR("No channels specified");
		adc_context_complete(&data->ctx, -EINVAL);
	} else if (adc_channels == 0U) {
		/* Filters run off their input channel, so there is nothing to trigger. */
		ret = ifx_hppass_get_fir_results(sequence->channels, data);
		if (ret != 0) {
			adc_context_complete(&data->ctx, ret);
		} else {
			adc_context_on_sampling_done(&data->ctx, data->dev);
		}
	} else if (ifx_hppass_sar_configure_group(ctrl_base, adc_channels, 0, CY_HPPASS_SAR_TRIG_0,
						  data->grp_samp_sel[0]) != 0) {
		LOG_ERR("Invalid channel group selection");
		adc_context_complete(&data->ctx, -EINVAL);
	} else {
		/* The sampler set just changed, so re-trim before triggering. */
		Cy_HPPASS_SAR_CrossTalkAdjust(data->trig0_grp_msk);

		/* Clear a stale group-0 event and arm the flag before the trigger fires. */
		key = irq_lock();
		sys_write32(IFX_HPPASS_SAR_INTR_RESULT_GROUP(0),
			    ctrl_base + IFX_HPPASS_SAR_RESULT_INTR);
		(void)sys_read32(ctrl_base + IFX_HPPASS_SAR_RESULT_INTR);
		sys_write32(adc_channels, ctrl_base + IFX_HPPASS_SAR_RESULT_UPDATED);
		data->conversion_pending = true;
		irq_unlock(key);

		ifx_hppass_ac_set_fw_trigger_pulse(cfg->mfd, IFX_HPPASS_TRIG_0_MSK);

#if defined(CONFIG_ADC_ASYNC)
		if (!data->ctx.asynchronous) {
#endif /* CONFIG_ADC_ASYNC */
			/*
			 * A synchronous conversion completes only once the MFD
			 * parent's autonomous controller is running and the
			 * firmware trigger reaches this group, both outside this
			 * driver's control.  Bound the poll so a stalled or
			 * mis-routed trigger fails the read with -ETIMEDOUT
			 * instead of spinning the calling thread forever.
			 */
			bool completed = false;

			for (uint32_t i = 0U;
			     i < CONFIG_ADC_INFINEON_HPPASS_SAR_POLL_TIMEOUT_US; i++) {
				result_status =
					sys_read32(ctrl_base + IFX_HPPASS_SAR_RESULT_UPDATED);
				if ((result_status & adc_channels) == adc_channels) {
					completed = true;
					break;
				}
				k_busy_wait(1);
			}

			/* Keep a late event from a timed-out read off the next one. */
			data->conversion_pending = false;

			if (!completed) {
				LOG_ERR("SAR conversion timed out (AC not running or "
					"trigger not routed?)");
				adc_context_complete(&data->ctx, -ETIMEDOUT);
				return;
			}

			ifx_hppass_get_group_results(ctrl_base, adc_channels, data);

			ret = ifx_hppass_get_fir_results(sequence->channels, data);
			if (ret != 0) {
				adc_context_complete(&data->ctx, ret);
				return;
			}

			adc_context_on_sampling_done(&data->ctx, data->dev);
#if defined(CONFIG_ADC_ASYNC)
		}
#endif /* CONFIG_ADC_ASYNC */
	}
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct ifx_hppass_sar_adc_data *data =
		CONTAINER_OF(ctx, struct ifx_hppass_sar_adc_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	}
}

/**
 * @brief Start read operation
 *
 * @param dev Pointer to the device structure for the driver instance.
 * @param sequence Pointer to the adc_sequence structure.
 *
 * Validates the read parameters, sets buffer pointer, and calls adc_context_start_read().
 */
static int start_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct ifx_hppass_sar_adc_data *data = dev->data;
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	uint32_t adc_channels = sequence->channels & IFX_HPPASS_SAR_CHAN_MSK;
	uint8_t fir_sel = IFX_HPPASS_SAR_FIR_SEL(sequence->channels);
	int ret;

	ret = adc_sequence_validate_buffer(sequence, POPCOUNT(sequence->channels), sizeof(int16_t));
	if (ret != 0) {
		LOG_ERR("Buffer too small");
		return ret;
	}

	if (sequence->resolution != IFX_HPPASS_SAR_ADC_RESOLUTION) {
		LOG_ERR("Unsupported resolution: %d", sequence->resolution);
		return -EINVAL;
	}

	if (sequence->channels == 0) {
		LOG_ERR("No channels specified");
		return -EINVAL;
	}

	if ((sequence->channels ^ (data->enabled_channels & sequence->channels)) != 0) {
		LOG_ERR("Channels not configured");
		return -EINVAL;
	}

	/* Catch an unreadable filter here so a mixed read does not convert first. */
	if ((data->fir_generic_mask & fir_sel) != fir_sel) {
		LOG_ERR("FIR taps exceed the channel range; read it with the vendor API");
		return -ENOTSUP;
	}

	if (sequence->oversampling != 0) {
		LOG_ERR("Oversampling not supported");
		return -EINVAL;
	}

	/* adc_read only ever fires group 0, and a filter-only read fires nothing. */
	if ((cfg->num_groups > 0) && (adc_channels != 0U)) {
		if (cfg->groups[0].declared != true) {
			LOG_ERR("adc_read needs group 0 in the sequencer");
			return -ENOTSUP;
		}
		if (adc_channels & ~cfg->groups[0].channels) {
			LOG_ERR("adc_read channels span outside group 0");
			return -EINVAL;
		}
	}

	data->buffer = sequence->buffer;
	adc_context_start_read(&data->ctx, sequence);

	return adc_context_wait_for_completion(&data->ctx);
}

/**
 * @brief ADC interrupt handler
 *
 * @param dev Pointer to the device structure for the driver instance.
 *
 * Interrupt Handler for the combined group results interrupt.  This handler is common all group
 * completion interrupts.  Individual group completion interrupts are available if needed for more
 * advanced ADC control.
 */
static void ifx_hppass_sar_adc_isr(const struct device *dev)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	mem_addr_t ctrl_base = cfg->ctrl_base;
#if defined(CONFIG_ADC_ASYNC)
	struct ifx_hppass_sar_adc_data *data = dev->data;
#endif /* CONFIG_ADC_ASYNC */
	LOG_DBG("SAR ADC combined results interrupt");

	uint32_t result_intr_status = sys_read32(ctrl_base + IFX_HPPASS_SAR_RESULT_INTR_MASKED);

	/* RESULT_INTR is write-1-to-clear (TRM 002-39445 §20.1.26). Read it
	 * back after clearing to force the write to complete before the ISR
	 * returns, so the same interrupt isn't re-triggered.
	 */
	sys_write32(result_intr_status, ctrl_base + IFX_HPPASS_SAR_RESULT_INTR);
	(void)sys_read32(ctrl_base + IFX_HPPASS_SAR_RESULT_INTR);

	if (result_intr_status & IFX_HPPASS_SAR_INTR_RESULT_GROUP(0)) {

#if defined(CONFIG_ADC_ASYNC)
		/*
		 * ctx.asynchronous still describes the request that just finished, so
		 * only the pending flag can say this event belongs to a live one.
		 */
		if (data->ctx.asynchronous && data->conversion_pending == true) {
			const struct adc_sequence *sequence = &data->ctx.sequence;
			uint32_t adc_channels = sequence->channels & IFX_HPPASS_SAR_CHAN_MSK;
			uint32_t result_status =
				sys_read32(ctrl_base + IFX_HPPASS_SAR_RESULT_UPDATED);

			if ((result_status & adc_channels) == adc_channels) {
				int ret;

				data->conversion_pending = false;

				ifx_hppass_get_group_results(ctrl_base, adc_channels, data);
				sys_write32(result_status & adc_channels,
					    ctrl_base + IFX_HPPASS_SAR_RESULT_UPDATED);

				ret = ifx_hppass_get_fir_results(sequence->channels, data);
				if (ret != 0) {
					adc_context_complete(&data->ctx, ret);
				} else {
					adc_context_on_sampling_done(&data->ctx, dev);
				}
			} else {
				/*
				 * Not all channels have completed yet.  This shouldn't happen, if
				 * configured correctly all channels in the group will be complete
				 * when this interrupt occurs.
				 */
				LOG_ERR("SAR Group 0: Not all channels completed.");
			}
		}
#endif /* CONFIG_ADC_ASYNC */
	}

	uint32_t fir_done = (result_intr_status & CY_HPPASS_INTR_SAR_RESULT_FIR) >>
			    HPPASS_SAR_CFG_SAR_RESULT_INTR_FIR_DONE_Pos;

	if (fir_done != 0U) {
		struct ifx_hppass_sar_adc_data *fir_data = dev->data;
		adc_ifx_hppass_sar_fir_callback_t callback;
		void *user_data;
		unsigned int key;

		key = irq_lock();
		callback = fir_data->fir_callback;
		user_data = fir_data->fir_callback_user_data;
		irq_unlock(key);

		if (callback != NULL) {
			callback(dev, fir_done, user_data);
		}
	}
}

#define IFX_INST_HAS_FIFO_IRQ_OR(inst) DT_INST_IRQ_HAS_NAME(inst, fifo) ||

static uint8_t ifx_hppass_sar_fifo_used(const struct ifx_hppass_sar_adc_config *cfg,
					uint8_t buf_idx)
{
	return FIELD_GET(HPPASS_MMIO_FIFO_USED_USED_Msk,
			 sys_read32(cfg->hppass_base + IFX_HPPASS_MMIO_FIFO_USED(buf_idx)));
}

static int16_t ifx_hppass_sar_fifo_pop(const struct ifx_hppass_sar_adc_config *cfg, uint8_t buf_idx,
				       uint8_t *chan_id)
{
	uint32_t word = sys_read32(cfg->hppass_base + IFX_HPPASS_MMIO_FIFO_RD_DATA(buf_idx));

	if (chan_id != NULL) {
		*chan_id = FIELD_GET(IFX_HPPASS_FIFO_RD_CHAN_ID, word);
	}

	return (int16_t)FIELD_GET(IFX_HPPASS_FIFO_RD_RESULT, word);
}

#if DT_INST_FOREACH_STATUS_OKAY(IFX_INST_HAS_FIFO_IRQ_OR) 0
/**
 * @brief FIFO watermark interrupt handler
 *
 * @param dev Pointer to the device structure for the driver instance.
 *
 * FIFO_LEVEL is level-sensitive with no write-1-to-clear (Regs TRM
 * 002-39445 §20.1.92).  Drain signalled buffers below their watermark
 * or it re-asserts immediately.
 */
static void ifx_hppass_sar_adc_fifo_isr(const struct device *dev)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	uint32_t fifo_status = sys_read32(cfg->hppass_base + IFX_HPPASS_MMIO_FIFO_INTR_MASKED);
	adc_ifx_hppass_sar_fifo_callback_t callback;
	void *user_data;
	unsigned int key;

	if (fifo_status == 0) {
		return;
	}

	key = irq_lock();
	callback = data->fifo_callback;
	user_data = data->fifo_callback_user_data;
	irq_unlock(key);

	if (callback != NULL) {
		callback(dev, fifo_status, user_data);
	} else {
		LOG_DBG("FIFO watermark hit with no callback registered, discarding data");
	}

	for (uint8_t i = 0; i < cfg->fifo.num_buffers; i++) {
		if ((fifo_status & ADC_IFX_HPPASS_SAR_FIFO_STATUS(i)) == 0) {
			continue;
		}

		uint8_t sample_count = ifx_hppass_sar_fifo_used(cfg, i);
		uint8_t to_pop = (sample_count >= cfg->fifo.levels[i])
					 ? (sample_count - cfg->fifo.levels[i] + 1U)
					 : 0U;

		to_pop = MIN(to_pop, sample_count);

		/* A registered callback that under-drains loses data silently otherwise. */
		if (to_pop > 0U && callback != NULL) {
			LOG_WRN("FIFO %u: callback left %u words, discarding", i, to_pop);
		}

		for (uint8_t pop = 0; pop < to_pop; pop++) {
			(void)ifx_hppass_sar_fifo_pop(cfg, i, NULL);
		}
	}
}
#endif

/**
 * @brief HPPASS MFD callback for FIFO overflow/underflow
 *
 * @param mfd_dev HPPASS MFD device (not this ADC instance).
 * @param cb      This instance's registered callback node.
 * @param events  IFX_HPPASS_INTR_FIFO_OVERFLOW / UNDERFLOW bits that fired.
 *
 * Reported on the combined HPPASS vector, not the FIFO level interrupt above.
 * Overflow means the trigger rate or watermark is misconfigured, so there is
 * nothing to recover at runtime - log and leave it to the integrator. Only
 * buffers drained by the watermark ISR are subscribed, so it cannot repeat on
 * every conversion; a polled buffer is the application's to read.
 */
static void ifx_hppass_sar_adc_fifo_err_handler(const struct device *mfd_dev,
						struct ifx_hppass_event_callback *cb,
						uint32_t events)
{
	ARG_UNUSED(mfd_dev);
	struct ifx_hppass_sar_adc_data *data =
		CONTAINER_OF(cb, struct ifx_hppass_sar_adc_data, fifo_err_cb);

	LOG_ERR("%s: FIFO overflow=0x%x underflow=0x%x", data->dev->name,
		events & IFX_HPPASS_INTR_FIFO_OVERFLOW,
		(events & IFX_HPPASS_INTR_FIFO_UNDERFLOW) >> 4);
}

/**
 * @brief Initialize PDL ADC configuration structure
 *
 * Builds the one-shot Cy_HPPASS_SAR_Init() argument from the device-tree
 * configuration on top of the fully initialized file-scope default.  The
 * default supplies a complete baseline so the structure is deterministic
 * regardless of which fields are overridden here.  Channel and group
 * pointers stay NULL; per-channel programming uses direct SAR_CHAN_CFG /
 * SAMP_GAIN / RESULT_MASK access at runtime.
 */
static void ifx_init_pdl_struct(cy_stc_hppass_sar_t *sar_cfg,
				const struct ifx_hppass_sar_adc_config *cfg)
{
	*sar_cfg = ifx_hppass_sar_pdl_cfg_struct_default;
	sar_cfg->vref =
		cfg->vref_internal_source ? CY_HPPASS_SAR_VREF_VDDA : CY_HPPASS_SAR_VREF_EXT;
	sar_cfg->offsetCal = cfg->offset_cal;
	sar_cfg->linearCal = cfg->linear_cal;
	sar_cfg->gainCal = cfg->gain_cal;
	sar_cfg->dirSampEnMsk = cfg->dir_samp_en_mask;
	sar_cfg->muxSampEnMsk = cfg->mux_samp_en_mask;
	sar_cfg->chanId = cfg->fifo_chan_id;
}

/*
 * Zephyr Driver API Functions
 */

/**
 * @brief ADC read implementation
 */
static int ifx_hppass_sar_adc_read(const struct device *dev, const struct adc_sequence *sequence)
{
	struct ifx_hppass_sar_adc_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

/**
 * @brief ADC read async implementation
 */
#ifdef CONFIG_ADC_ASYNC
static int ifx_hppass_sar_adc_read_async(const struct device *dev,
					 const struct adc_sequence *sequence,
					 struct k_poll_signal *async)
{
	struct ifx_hppass_sar_adc_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, async);
	ret = start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);
	return ret;
}
#endif

/* The only CHAN_CFG bits the driver sets; everything else stays at zero. */
static uint32_t ifx_hppass_sar_chan_cfg(const struct ifx_hppass_sar_adc_config *cfg, uint8_t ch)
{
	uint32_t val = FIELD_PREP(IFX_HPPASS_SAR_CHAN_CFG_FIFO_SEL, cfg->chan_fifo_sel[ch]);

	/* v3 adds selectable alignment; keep results right-aligned as on v1. */
	if (IS_ENABLED(CONFIG_ADC_INFINEON_HPPASS_SAR_V3)) {
		val |= IFX_HPPASS_SAR_CHAN_CFG_RIGHT_ALIGN;
	}

	return val;
}

/**
 * @brief Configure ADC channel
 *
 * Validates params, writes SAR_CHAN_CFG, RESULT_MASK, and SAMP_GAIN for one channel.
 */
static int ifx_hppass_sar_adc_channel_setup(const struct device *dev,
					    const struct adc_channel_cfg *channel_cfg)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	mem_addr_t ctrl_base = cfg->ctrl_base;

	if (channel_cfg->differential) {
		LOG_ERR("Differential channels not supported");
		return -ENOTSUP;
	}

	/* Filters have no sampler and no CHAN_CFG entry; the fir node holds their setup. */
	if ((IFX_HPPASS_SAR_FIR_MSK & BIT(channel_cfg->channel_id)) != 0U) {
		uint8_t fir_idx = channel_cfg->channel_id - CY_HPPASS_SAR_FIR_0_IDX;

		if (cfg->fir[fir_idx].declared != true) {
			LOG_ERR("FIR %u is not described in devicetree", fir_idx);
			return -ENOTSUP;
		}

		adc_context_lock(&data->ctx, false, NULL);
		data->enabled_channels |= BIT(channel_cfg->channel_id);
		adc_context_release(&data->ctx, 0);

		return 0;
	}

	if (channel_cfg->channel_id >= IFX_HPPASS_SAR_USABLE_CHANNELS) {
		LOG_ERR("Invalid channel ID: %d", channel_cfg->channel_id);
		return -EINVAL;
	}

	if (channel_cfg->gain != ADC_GAIN_1 && channel_cfg->gain != ADC_GAIN_3 &&
	    channel_cfg->gain != ADC_GAIN_6 && channel_cfg->gain != ADC_GAIN_12) {
		LOG_ERR("Gain setting not supported");
		return -EINVAL;
	}

	/*
	 * The HPPASS SAR hardware block does not support setting the reference individually per
	 * channel.  The device can select internal or external reference that will apply to all ADC
	 * channels.
	 */
	if (channel_cfg->reference != ADC_REF_INTERNAL &&
	    channel_cfg->reference != ADC_REF_EXTERNAL0) {
		LOG_ERR("Reference setting not supported");
		return -EINVAL;
	}

	/*
	 * The HPPASS SAR Hardware block does not support setting acquisition time per channel.  The
	 * device has three sampling time configuration registers.  These registers are used to
	 * configure the sample time for a group rather than individual channels.
	 */
	if (channel_cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT) {
		LOG_ERR("Invalid channel acquisition time, expected ADC_ACQ_TIME_DEFAULT");
		return -EINVAL;
	}

	/*
	 * Whole-register write, so a channel is always single-ended, unsigned,
	 * full-range, no averaging.
	 * FIFO_SEL and the RESULT_MASK bit below are independent - a FIFO-routed
	 * channel still updates CHAN_RESULT, which is what lets adc_read() and the
	 * FIFO callback share a channel.
	 */
	uint32_t chan_cfg_reg = ifx_hppass_sar_chan_cfg(cfg, channel_cfg->channel_id);

	/*
	 * RESULT_MASK and SAMP_GAIN are shared across all channels and are
	 * updated read-modify-write below.  Serialize against concurrent
	 * channel setup and against an in-flight conversion via the existing
	 * adc_context lock to avoid lost updates.
	 */
	adc_context_lock(&data->ctx, false, NULL);

	sys_write32(chan_cfg_reg, ctrl_base + IFX_HPPASS_SAR_CHAN_CFG(channel_cfg->channel_id));

	sys_write32(sys_read32(ctrl_base + IFX_HPPASS_SAR_RESULT_MASK) |
			    (1UL << channel_cfg->channel_id),
		    ctrl_base + IFX_HPPASS_SAR_RESULT_MASK);

	/*
	 * SAMP_GAIN has one 2-bit field per sampler (12 direct in bits [23:0],
	 * 4 muxed in [31:24]).  Muxed samplers are shared by several channels,
	 * so map the channel to its sampler to pick the field.
	 */
	uint32_t sampler_gain;
	uint32_t sampler_idx =
		(channel_cfg->channel_id < DIRECT_CHANNEL_CNT)
			? channel_cfg->channel_id
			: (DIRECT_CHANNEL_CNT +
			   (channel_cfg->channel_id - DIRECT_CHANNEL_CNT) /
				   MUXED_CHANNELS_PER_SAMPLER);
	uint32_t gain_shift = sampler_idx * IFX_HPPASS_SAR_SAMPLER_GAIN_WIDTH;

	switch (channel_cfg->gain) {
	case ADC_GAIN_1:
		sampler_gain = 0;
		break;
	case ADC_GAIN_3:
		sampler_gain = 1;
		break;
	case ADC_GAIN_6:
		sampler_gain = 2;
		break;
	case ADC_GAIN_12:
		sampler_gain = 3;
		break;
	default:
		sampler_gain = 0;
		break;
	}

	uint32_t samp_gain = sys_read32(ctrl_base + IFX_HPPASS_SAR_SAMP_GAIN);

	samp_gain &= ~(IFX_HPPASS_SAR_SAMPLER_GAIN_MSK << gain_shift);
	samp_gain |= (sampler_gain << gain_shift);
	sys_write32(samp_gain, ctrl_base + IFX_HPPASS_SAR_SAMP_GAIN);

#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
	data->samp_gain = samp_gain;
#endif

	data->enabled_channels |= BIT(channel_cfg->channel_id);

	adc_context_release(&data->ctx, 0);

	return 0;
}

/**
 * @brief Mux samplers a channel mask draws on
 *
 * One bit per mux sampler (0-3).
 */
static uint32_t ifx_hppass_sar_mux_samplers(uint32_t channels)
{
	uint32_t samplers = 0;

	for (uint32_t n = 0; n < CY_HPPASS_SAR_MUX_SAMP_NUM; n++) {
		if ((channels & ADC_SAMPLER_CHANNEL_GROUP(n)) != 0U) {
			samplers |= BIT(n);
		}
	}

	return samplers;
}

/**
 * @brief Register/unregister the FIFO watermark callback (vendor API)
 */
int adc_ifx_hppass_sar_fifo_set_callback(const struct device *dev,
					 adc_ifx_hppass_sar_fifo_callback_t callback,
					 void *user_data)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	unsigned int key;

	if (cfg->fifo_enabled != true) {
		return -ENOTSUP;
	}

	key = irq_lock();
	data->fifo_callback = callback;
	data->fifo_callback_user_data = user_data;
	irq_unlock(key);

	return 0;
}

/**
 * @brief Shared buffer-index validation for the vendor FIFO API
 */
static int ifx_hppass_sar_fifo_check(const struct ifx_hppass_sar_adc_config *cfg, uint8_t buf_idx)
{
	if (cfg->fifo_enabled != true) {
		return -ENOTSUP;
	}

	if (buf_idx >= cfg->fifo.num_buffers) {
		return -EINVAL;
	}

	return 0;
}

/**
 * @brief Shared read loop for adc_ifx_hppass_sar_fifo_read()/_read_chan_id()
 */
static int ifx_hppass_sar_fifo_read_common(const struct device *dev, uint8_t buf_idx,
					   int16_t *data_out, uint8_t *chan_id_out,
					   uint8_t max_words)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	unsigned int key;
	uint8_t words;
	int ret;

	if (data_out == NULL) {
		return -EINVAL;
	}

	ret = ifx_hppass_sar_fifo_check(cfg, buf_idx);
	if (ret != 0) {
		return ret;
	}

	key = irq_lock();

	/* Reading an empty buffer returns garbage and latches UNDERFLOW. */
	words = MIN(ifx_hppass_sar_fifo_used(cfg, buf_idx), max_words);

	for (uint8_t i = 0; i < words; i++) {
		data_out[i] = ifx_hppass_sar_fifo_pop(cfg, buf_idx,
						      chan_id_out != NULL ? &chan_id_out[i] : NULL);
	}

	irq_unlock(key);

	return words;
}

/**
 * @brief Get the current fill level of a FIFO buffer (vendor API)
 */
int adc_ifx_hppass_sar_fifo_get_size(const struct device *dev, uint8_t buf_idx, uint8_t *size)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	int ret;

	if (size == NULL) {
		return -EINVAL;
	}

	ret = ifx_hppass_sar_fifo_check(cfg, buf_idx);
	if (ret != 0) {
		return ret;
	}

	*size = ifx_hppass_sar_fifo_used(cfg, buf_idx);

	return 0;
}

/**
 * @brief Read data from a FIFO buffer (vendor API)
 */
int adc_ifx_hppass_sar_fifo_read(const struct device *dev, uint8_t buf_idx, int16_t *data_out,
				 uint8_t max_words)
{
	return ifx_hppass_sar_fifo_read_common(dev, buf_idx, data_out, NULL, max_words);
}

/**
 * @brief Read data and channel IDs from a FIFO buffer (vendor API)
 */
int adc_ifx_hppass_sar_fifo_read_chan_id(const struct device *dev, uint8_t buf_idx,
					 int16_t *data_out, uint8_t *chan_id_out, uint8_t max_words)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;

	if (chan_id_out == NULL) {
		return -EINVAL;
	}

	/* Without CHAN_ID_EN the tag bits read back as zero, not as channel 0. */
	if (cfg->fifo_chan_id != true) {
		return -ENOTSUP;
	}

	return ifx_hppass_sar_fifo_read_common(dev, buf_idx, data_out, chan_id_out, max_words);
}

static void ifx_hppass_sar_fir_write(const struct ifx_hppass_sar_adc_config *cfg, uint8_t fir_idx,
				     const int16_t *coef)
{
	const struct ifx_hppass_sar_fir_config *fir = &cfg->fir[fir_idx];
	/* CHANNEL_SEL 0 leaves the filter unconnected, so channel N is N + 1. */
	uint32_t fir_cfg =
		FIELD_PREP(HPPASS_SAR_CFG_FIR_CFG_CHANNEL_SEL_Msk, fir->input_channel + 1U) |
		FIELD_PREP(HPPASS_SAR_CFG_FIR_CFG_WAIT_TAP_INIT_Msk, fir->wait_tap_init) |
		FIELD_PREP(HPPASS_SAR_CFG_FIR_CFG_FIFO_SEL_Msk, fir->fifo_sel);

#if defined(CONFIG_ADC_INFINEON_HPPASS_SAR_V3)
	/* FIR_RESULT is 32-bit on v3; right-align it like the channel results. */
	fir_cfg |= HPPASS_SAR_CFG_FIR_CFG_FIR_RESULT_ALIGN_Msk;
#endif

	sys_write32(fir_cfg, cfg->ctrl_base + IFX_HPPASS_SAR_FIR_CFG(fir_idx));

	for (uint8_t tap = 0; tap < CY_HPPASS_FIR_TAP_NUM; tap++) {
		sys_write32(FIELD_PREP(HPPASS_SAR_FIR_FIR_COEFS_COEF_Msk, (uint16_t)coef[tap]),
			    cfg->ctrl_base + IFX_HPPASS_SAR_FIR_COEFS(fir_idx) + tap * 4U);
	}
}

static int ifx_hppass_sar_fir_check(const struct ifx_hppass_sar_adc_config *cfg, uint8_t fir_idx)
{
	if (fir_idx >= CY_HPPASS_FIR_NUM) {
		return -EINVAL;
	}

	if (cfg->fir[fir_idx].declared != true) {
		return -ENOTSUP;
	}

	return 0;
}

/**
 * @brief Read the latest FIR output (vendor API)
 */
int adc_ifx_hppass_sar_fir_read(const struct device *dev, uint8_t fir_idx, int16_t *result)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	unsigned int key;
	uint32_t msk;
	int ret;

	if (result == NULL) {
		return -EINVAL;
	}

	ret = ifx_hppass_sar_fir_check(cfg, fir_idx);
	if (ret != 0) {
		return ret;
	}

	/* FIR_RESULT is undefined until written (Regs TRM §20.1.17), so trust only the bit. */
	msk = CY_HPPASS_SAR_FIR_0_MSK << fir_idx;

	key = irq_lock();

	if ((sys_read32(cfg->ctrl_base + IFX_HPPASS_SAR_FIR_RESULT_UPDATED) & msk) == 0U) {
		irq_unlock(key);
		return -EAGAIN;
	}

	*result = (int16_t)sys_read32(cfg->ctrl_base + IFX_HPPASS_SAR_FIR_RESULT(fir_idx));

	/* adc_read() of the filter channel still needs the value once the bit is gone. */
	data->fir_result_cache[fir_idx] = *result;
	data->fir_valid_mask |= BIT(fir_idx);

	sys_write32(msk, cfg->ctrl_base + IFX_HPPASS_SAR_FIR_RESULT_UPDATED);

	irq_unlock(key);

	return 0;
}

/**
 * @brief Load new FIR coefficients (vendor API)
 */
int adc_ifx_hppass_sar_fir_set_coefficients(const struct device *dev, uint8_t fir_idx,
					    const int16_t *coef, size_t num_coef)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	int16_t taps[CY_HPPASS_FIR_TAP_NUM] = {0};
	int32_t abs_sum = 0;
	unsigned int key;
	int ret;

	if (coef == NULL || num_coef == 0U || num_coef > CY_HPPASS_FIR_TAP_NUM) {
		return -EINVAL;
	}

	ret = ifx_hppass_sar_fir_check(cfg, fir_idx);
	if (ret != 0) {
		return ret;
	}

	/* Same limit devicetree taps get at build time. */
	for (size_t i = 0; i < num_coef; i++) {
		abs_sum += (coef[i] < 0) ? -(int32_t)coef[i] : coef[i];
	}
	if (abs_sum >= IFX_HPPASS_SAR_FIR_GAIN_LIMIT) {
		return -EINVAL;
	}

	/* The filter always runs 16 taps, so a shorter response pads with zero. */
	memcpy(taps, coef, num_coef * sizeof(taps[0]));

	/* Keeps adc_read() from firing a conversion between the busy check and the writes. */
	adc_context_lock(&data->ctx, false, NULL);

	/* The PDL only reprograms a filter with the AC stopped and the SAR idle. */
	if (ifx_hppass_ac_is_running(cfg->mfd) == true || Cy_HPPASS_SAR_IsBusy() == true) {
		adc_context_release(&data->ctx, 0);
		return -EBUSY;
	}

	ifx_hppass_sar_fir_write(cfg, fir_idx, taps);

	/* New taps invalidate the last result; make both read paths wait for a fresh one. */
	key = irq_lock();
	sys_write32(CY_HPPASS_SAR_FIR_0_MSK << fir_idx,
		    cfg->ctrl_base + IFX_HPPASS_SAR_FIR_RESULT_UPDATED);
	data->fir_valid_mask &= (uint8_t)~BIT(fir_idx);
	if (ifx_hppass_sar_fir_fits_channel(taps) == true) {
		data->fir_generic_mask |= BIT(fir_idx);
	} else {
		data->fir_generic_mask &= (uint8_t)~BIT(fir_idx);
	}
	irq_unlock(key);

#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
	memcpy(data->fir_coef[fir_idx], taps, sizeof(data->fir_coef[fir_idx]));
#endif

	adc_context_release(&data->ctx, 0);

	return 0;
}

/**
 * @brief Read back the programmed FIR coefficients (vendor API)
 */
int adc_ifx_hppass_sar_fir_get_coefficients(const struct device *dev, uint8_t fir_idx,
					    int16_t *coef, size_t num_coef)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	mem_addr_t coefs;
	int ret;

	if (coef == NULL || num_coef != CY_HPPASS_FIR_TAP_NUM) {
		return -EINVAL;
	}

	ret = ifx_hppass_sar_fir_check(cfg, fir_idx);
	if (ret != 0) {
		return ret;
	}

	/* FIR_COEFS is retained (Regs TRM §20.1.40), so it holds the live taps. */
	coefs = cfg->ctrl_base + IFX_HPPASS_SAR_FIR_COEFS(fir_idx);

	adc_context_lock(&data->ctx, false, NULL);
	for (uint8_t tap = 0; tap < CY_HPPASS_FIR_TAP_NUM; tap++) {
		coef[tap] = (int16_t)FIELD_GET(HPPASS_SAR_FIR_FIR_COEFS_COEF_Msk,
					       sys_read32(coefs + tap * 4U));
	}
	adc_context_release(&data->ctx, 0);

	return 0;
}

/**
 * @brief Register/unregister the FIR result callback (vendor API)
 */
int adc_ifx_hppass_sar_fir_set_callback(const struct device *dev,
					adc_ifx_hppass_sar_fir_callback_t callback, void *user_data)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	unsigned int key;

	if (cfg->fir[0].declared != true && cfg->fir[1].declared != true) {
		return -ENOTSUP;
	}

	key = irq_lock();
	data->fir_callback = callback;
	data->fir_callback_user_data = user_data;
	irq_unlock(key);

	return 0;
}

/**
 * @brief (Re)program the SAR core registers
 *
 * Loads SFLASH calibration, the sampling timers, the sequencer groups, the FIR
 * filters and the FIFO, and arms the result interrupts. Shared by init and the
 * S2RAM warm-boot path.
 */
static int ifx_hppass_sar_adc_hw_reinit(const struct device *dev)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	cy_stc_hppass_sar_t sar_cfg;
	uint8_t done_msk = 0;
	uint8_t compensated_sets = 0;
	uint32_t intr_mask = 0U;
	int ret;

	ifx_init_pdl_struct(&sar_cfg, cfg);

	for (uint8_t slot = 0; slot < data->samp_slots_used; slot++) {
		sar_cfg.sampTime[slot] = data->samp_slot_cycles[slot];
	}

	/*
	 * Cy_HPPASS_SAR_Init() copies SFLASH calibration into
	 * SAR_CALOFFST[0..3]/CALGAINC/CALGAINF and populates the PDL
	 * calOffsetMirror[] table.  The cross-talk compensation below reads
	 * that table, so this call must stay.
	 */
	if (Cy_HPPASS_SAR_Init(&sar_cfg) != CY_RSLT_SUCCESS) {
		LOG_ERR("Failed to initialize HPPASS SAR ADC");
		return -EIO;
	}

	/* A channel owned by a hardware-triggered group may never see adc_channel_setup(). */
	for (uint8_t ch = 0; ch < CY_HPPASS_SAR_CHAN_NUM; ch++) {
		if (cfg->chan_fifo_sel[ch] != IFX_HPPASS_SAR_FIFO_DISABLED) {
			sys_write32(ifx_hppass_sar_chan_cfg(cfg, ch),
				    cfg->ctrl_base + IFX_HPPASS_SAR_CHAN_CFG(ch));
		}
	}

	/* Write SEQ_ENTRY register for each declared group */
	for (uint8_t grp = 0; grp < CY_HPPASS_SAR_GRP_NUM; grp++) {
		if (cfg->groups[grp].declared != true) {
			continue;
		}
		ret = ifx_hppass_sar_configure_group(cfg->ctrl_base, cfg->groups[grp].channels, grp,
						     cfg->groups[grp].trigger,
						     data->grp_samp_sel[grp]);
		if (ret != 0) {
			LOG_ERR("Failed to configure group %u", grp);
			return ret;
		}
	}

	/*
	 * CrossTalkAdjust() reads the sampler set out of SEQ_GROUP[] and wants one
	 * mask per set of groups that sample together (cy_hppass_sar.h), so it runs
	 * here rather than per group.  Only the set compensated last keeps its trim,
	 * since the CALOFFST trim is shared by every group.  A group with no trigger
	 * never samples, so it takes no part (Regs TRM §20.1.5, CONT).
	 */
	for (uint8_t grp = 0; grp < CY_HPPASS_SAR_GRP_NUM; grp++) {
		uint32_t set_channels = 0;
		uint8_t set_msk = 0;

		if (cfg->groups[grp].declared != true || (done_msk & BIT(grp)) != 0U ||
		    cfg->groups[grp].trigger == CY_HPPASS_SAR_TRIG_DISABLED) {
			continue;
		}
		for (uint8_t peer = grp; peer < CY_HPPASS_SAR_GRP_NUM; peer++) {
			if (cfg->groups[peer].declared == true &&
			    cfg->groups[peer].trigger == cfg->groups[grp].trigger) {
				set_msk |= BIT(peer);
				set_channels |= cfg->groups[peer].channels;
			}
		}
		done_msk |= set_msk;

		if (cfg->groups[grp].trigger == CY_HPPASS_SAR_TRIG_0) {
			data->trig0_grp_msk = set_msk;
		}
		Cy_HPPASS_SAR_CrossTalkAdjust(set_msk);

		if ((POPCOUNT(set_channels & ADC_SAMPLER_DIRECT_MASK) +
		     POPCOUNT(ifx_hppass_sar_mux_samplers(set_channels))) >
		    IFX_HPPASS_SAR_CROSSTALK_MIN_SAMPLERS) {
			compensated_sets++;
		}
	}

	if (compensated_sets > 1) {
		LOG_WRN("%u independently triggered group sets; only the last is cross-talk "
			"compensated", compensated_sets);
	}

	if (data->trig0_grp_msk == 0U) {
		data->trig0_grp_msk = BIT(0);
	}

	for (uint8_t idx = 0; idx < CY_HPPASS_FIR_NUM; idx++) {
		uint32_t msk = CY_HPPASS_SAR_FIR_0_MSK << idx;
#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
		/* Live taps, so coefficients loaded at runtime survive a power loss. */
		const int16_t *taps = data->fir_coef[idx];
#else
		const int16_t *taps = cfg->fir[idx].coef;
#endif

		if (cfg->fir[idx].declared != true) {
			continue;
		}

		ifx_hppass_sar_fir_write(cfg, idx, taps);

		/* SAR_Init() cleared RESULT_MASK; the filter result needs its bit back. */
		sys_set_bits(cfg->ctrl_base + IFX_HPPASS_SAR_FIR_RESULT_MASK, msk);

		/* A bit left set over a warm reset would pass a stale result as fresh. */
		sys_write32(msk, cfg->ctrl_base + IFX_HPPASS_SAR_FIR_RESULT_UPDATED);
		data->fir_valid_mask &= (uint8_t)~BIT(idx);

		if (ifx_hppass_sar_fir_fits_channel(taps) == true) {
			data->fir_generic_mask |= BIT(idx);
		} else {
			data->fir_generic_mask &= (uint8_t)~BIT(idx);
		}
	}

	if (cfg->fifo_enabled == true) {
		sys_write32(FIELD_PREP(HPPASS_MMIO_FIFO_CFG_SEL_Msk, cfg->fifo.mode),
			    cfg->hppass_base + IFX_HPPASS_MMIO_FIFO_CFG);

		/*
		 * LEVEL is programmed as level-1, so every entry needs a legal
		 * 1+..depth value even for buffers the split leaves unused or whose
		 * devicetree level of 0 means "no watermark".  Those stay masked.
		 */
		for (uint8_t i = 0; i < CY_HPPASS_FIFO_NUM; i++) {
			uint8_t level = (i < cfg->fifo.num_buffers) ? cfg->fifo.levels[i] : 0U;

			level = (level > 0U) ? level : cfg->fifo.depth;
			sys_write32(FIELD_PREP(HPPASS_MMIO_FIFO_LEVEL_LEVEL_Msk, level - 1U),
				    cfg->hppass_base + IFX_HPPASS_MMIO_FIFO_LEVEL(i));
		}

		if (cfg->fifo_irq_present == true) {
			sys_write32(cfg->fifo.watermark_mask & CY_HPPASS_INTR_FIFO,
				    cfg->hppass_base + IFX_HPPASS_MMIO_FIFO_INTR_MASK);
		}
	}

#if defined(CONFIG_ADC_ASYNC)
	/*
	 * Only group 0 has a reader. ENTRY_DONE for the other groups would cost an
	 * interrupt per conversion with nothing to do. A power loss clears this
	 * mask; irq_func() is idempotent.
	 */
	intr_mask = IFX_HPPASS_SAR_INTR_RESULT_GROUP(0);
#endif /* CONFIG_ADC_ASYNC */

	/* FIR_DONE shares this register with the group bits. */
	for (uint8_t idx = 0; idx < CY_HPPASS_FIR_NUM; idx++) {
		if (cfg->fir[idx].result_interrupt == true) {
			intr_mask |= CY_HPPASS_INTR_SAR_RESULT_FIR_0 << idx;
		}
	}

	sys_write32(intr_mask, cfg->ctrl_base + IFX_HPPASS_SAR_RESULT_INTR_MASK);
	cfg->irq_func();

	return 0;
}

/**
 * @brief Initialize ADC device
 */
static int ifx_hppass_sar_adc_init(const struct device *dev)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	uint32_t all_grp_channels = 0;
	uint32_t all_grp_mux = 0;
	uint32_t shared_mux = 0;
	int ret;

	data->dev = dev;

	LOG_DBG("Initializing HPPASS SAR ADC");

	/*
	 * The MFD parent (infineon,hppass-analog) enables the HPPASS block and
	 * brings up the clock, power, and AREF/Vref that the SAR depends on.
	 * It must be ready before any SAR register access below.
	 */
	if (!device_is_ready(cfg->mfd)) {
		LOG_ERR("HPPASS MFD parent not ready");
		return -ENODEV;
	}

	/* Validate the group set before configuring the SAR. */
	for (uint8_t grp = 0; grp < CY_HPPASS_SAR_GRP_NUM; grp++) {
		uint32_t mux_samplers;

		if (cfg->groups[grp].declared != true) {
			continue;
		}
		if (all_grp_channels & cfg->groups[grp].channels) {
			LOG_ERR("Channel overlap in group %u", grp);
			return -EINVAL;
		}
		all_grp_channels |= cfg->groups[grp].channels;

		mux_samplers = ifx_hppass_sar_mux_samplers(cfg->groups[grp].channels);
		shared_mux |= all_grp_mux & mux_samplers;
		all_grp_mux |= mux_samplers;
	}

	/* 3 timers serve 8 groups, so equal apertures share one (Arch TRM §27.2.2.2). */
	for (uint8_t grp = 0; grp < CY_HPPASS_SAR_GRP_NUM; grp++) {
		uint16_t cycles = cfg->groups[grp].samp_time_cycles;
		uint8_t slot;

		/* Without a sequencer node, adc_read() uses group 0 on its own. */
		if (cfg->groups[grp].declared != true && (grp != 0U || cfg->num_groups > 0)) {
			continue;
		}

		if (cycles == 0U) {
			cycles = IFX_HPPASS_SAR_SAMP_TIME_DEFAULT;
		}

		for (slot = 0; slot < data->samp_slots_used; slot++) {
			if (data->samp_slot_cycles[slot] == cycles) {
				break;
			}
		}
		if (slot == data->samp_slots_used) {
			if (data->samp_slots_used == CY_HPPASS_SAR_SAMP_TIME_NUM) {
				LOG_ERR("More than %u distinct sample times requested",
					CY_HPPASS_SAR_SAMP_TIME_NUM);
				return -EINVAL;
			}
			data->samp_slot_cycles[data->samp_slots_used] = cycles;
			data->samp_slots_used++;
		}
		data->grp_samp_sel[grp] = CY_HPPASS_SAR_SAMP_TIME_0 + slot;
	}

	/* A shared mux route needs settling time (Arch TRM §27.2.2.3). */
	for (uint8_t grp = 0; grp < CY_HPPASS_SAR_GRP_NUM; grp++) {
		if (cfg->groups[grp].declared != true) {
			continue;
		}
		if ((shared_mux & ifx_hppass_sar_mux_samplers(cfg->groups[grp].channels)) != 0U &&
		    cfg->groups[grp].samp_time_cycles == 0U) {
			LOG_ERR("Group %u shares a mux sampler but sets no sample time", grp);
			return -EINVAL;
		}

		/* Without CONT a disabled trigger never fires (Regs TRM §20.1.5). */
		if (cfg->groups[grp].trigger == CY_HPPASS_SAR_TRIG_DISABLED) {
			continue;
		}

		for (uint8_t peer = grp + 1; peer < CY_HPPASS_SAR_GRP_NUM; peer++) {
			if (cfg->groups[peer].declared != true ||
			    cfg->groups[peer].trigger != cfg->groups[grp].trigger) {
				continue;
			}

			/* Cross-talk is only defined for a trigger set with one sampling timer. */
			if (data->grp_samp_sel[peer] != data->grp_samp_sel[grp]) {
				LOG_ERR("Groups %u and %u share a trigger but not a sample time",
					grp, peer);
				return -EINVAL;
			}

			/* One input per mux at a time (Arch TRM §27.2.2.3). */
			if ((ifx_hppass_sar_mux_samplers(cfg->groups[grp].channels) &
			     ifx_hppass_sar_mux_samplers(cfg->groups[peer].channels)) != 0U) {
				LOG_ERR("Groups %u and %u share a trigger and a mux sampler", grp,
					peer);
				return -EINVAL;
			}
		}
	}

	for (uint8_t idx = 0; idx < CY_HPPASS_FIR_NUM; idx++) {
		uint8_t chan = cfg->fir[idx].input_channel;

		if (cfg->fir[idx].declared != true) {
			continue;
		}

		/* A mux sampler serves several channels, so its enable bit is not enough. */
		if ((cfg->channel_mask & BIT(chan)) == 0U) {
			LOG_ERR("FIR %u: channel %u has no enabled channel node", idx, chan);
			return -EINVAL;
		}

#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
		memcpy(data->fir_coef[idx], cfg->fir[idx].coef, sizeof(data->fir_coef[idx]));
#endif
	}

	ret = ifx_hppass_sar_adc_hw_reinit(dev);
	if (ret != 0) {
		return ret;
	}

	/*
	 * Registers a callback on the shared MFD, so it runs once nothing else can
	 * fail. Not in hw_reinit() because re-adding the node must not be linked twice
	 * in the MFD callback list, and the MFD restores its interrupt mask after power-up.
	 */
	if (cfg->fifo_enabled == true) {
		/* Only buffers the watermark ISR drains report errors. */
		uint8_t err_bufs = (cfg->fifo_irq_present == true) ? cfg->fifo.watermark_mask : 0;

		if (err_bufs != 0) {
			data->fifo_err_cb.event_mask = IFX_HPPASS_SAR_FIFO_ERR_BITS(err_bufs);
			data->fifo_err_cb.handler = ifx_hppass_sar_adc_fifo_err_handler;

			ret = ifx_hppass_add_callback(cfg->mfd, &data->fifo_err_cb);
			if (ret != 0) {
				LOG_ERR("Failed to register HPPASS FIFO error callback");
				return ret;
			}
		}
	}

	adc_context_unlock_unconditionally(&data->ctx);

	return 0;
}

#ifdef CONFIG_PM_DEVICE
#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
/*
 * Replay per-channel state (RESULT_MASK, CHAN_CFG, SAMP_GAIN) that
 * channel_setup() programmed; SAR_Init() does not restore it and the app does
 * not re-run channel_setup() after wake.  No-op at cold init.  Only needed
 * after S2RAM power loss; regular DeepSleep retains this state.
 */
static void ifx_hppass_sar_adc_replay_channels(const struct device *dev)
{
	const struct ifx_hppass_sar_adc_config *cfg = dev->config;
	struct ifx_hppass_sar_adc_data *data = dev->data;
	mem_addr_t ctrl_base = cfg->ctrl_base;
	uint32_t enabled = data->enabled_channels;

	if (enabled == 0U) {
		return;
	}

	for (uint32_t ch = 0U; ch < HPPASS_SAR_ADC_MAX_CHANNELS; ch++) {
		if ((enabled & BIT(ch)) != 0U) {
			sys_write32(ifx_hppass_sar_chan_cfg(cfg, ch),
				    ctrl_base + IFX_HPPASS_SAR_CHAN_CFG(ch));
		}
	}

	sys_write32(sys_read32(ctrl_base + IFX_HPPASS_SAR_RESULT_MASK) | enabled,
		    ctrl_base + IFX_HPPASS_SAR_RESULT_MASK);
	sys_write32(data->samp_gain, ctrl_base + IFX_HPPASS_SAR_SAMP_GAIN);
}
#endif /* CONFIG_PM_S2RAM || CONFIG_PM_DEVICE_POWER_DOMAIN */

/*
 * DeepSleep retains the SAR config and the MFD parent restores the calibration,
 * so this child only refuses to suspend mid-conversion.  A full power loss
 * (S2RAM) reloads the SAR core and replays per-channel state.
 */
static int ifx_hppass_sar_adc_pm_action(const struct device *dev, enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		/* Refuse while a conversion is in flight. */
		if (Cy_HPPASS_SAR_IsBusy()) {
			return -EBUSY;
		}
		break;
	case PM_DEVICE_ACTION_RESUME:
		/* Config retained; the MFD parent restored the SAR calibration. */
		break;
#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
	case PM_DEVICE_ACTION_TURN_ON: {
		struct ifx_hppass_sar_adc_data *data = dev->data;
		int ret;

		/* An app-driven TURN_ON can race a read; on the warm-boot path the
		 * semaphore is free, so this never pends with interrupts locked.
		 */
		adc_context_lock(&data->ctx, false, NULL);
		ret = ifx_hppass_sar_adc_hw_reinit(dev);
		if (ret == 0) {
			ifx_hppass_sar_adc_replay_channels(dev);
		}
		adc_context_release(&data->ctx, 0);
		if (ret != 0) {
			return ret;
		}
		break;
	}
#endif
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

#ifdef CONFIG_ADC_ASYNC
#define ADC_IFX_HPPASS_SAR_DRIVER_API(n)                                                           \
	static DEVICE_API(adc, adc_ifx_hppass_sar_driver_api_##n) = {                              \
		.channel_setup = ifx_hppass_sar_adc_channel_setup,                                 \
		.read = ifx_hppass_sar_adc_read,                                                   \
		.read_async = ifx_hppass_sar_adc_read_async,                                       \
		.ref_internal = DT_INST_PROP(n, vref_mv),                                          \
	};
#else
#define ADC_IFX_HPPASS_SAR_DRIVER_API(n)                                                           \
	static DEVICE_API(adc, adc_ifx_hppass_sar_driver_api_##n) = {                              \
		.channel_setup = ifx_hppass_sar_adc_channel_setup,                                 \
		.read = ifx_hppass_sar_adc_read,                                                   \
		.ref_internal = DT_INST_PROP(n, vref_mv),                                          \
	};
#endif

/*
 * Devicetree channel discovery
 *
 * Each direct channel owns a sampler; the rest share the mux samplers, four
 * inputs each on v1 and six on v3, so one enable bit covers a whole mux set.
 */

/* Channel nodes are the only ADC children carrying the generic channel properties. */
#define IFX_SAR_CHAN_MASK_BIT(child)                                                               \
	COND_CODE_1(DT_NODE_HAS_PROP(child, zephyr_gain), (BIT(DT_REG_ADDR(child))), (0)) |

/* Bitmap of every enabled channel node. */
#define IFX_HPPASS_SAR_CHAN_MASK(inst)                                                             \
	(DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, IFX_SAR_CHAN_MASK_BIT) 0)

#define IFX_HPPASS_SAR_DIR_MASK(inst) (IFX_HPPASS_SAR_CHAN_MASK(inst) & ADC_SAMPLER_DIRECT_MASK)

#define IFX_HPPASS_SAR_MUX_BIT(inst, n)                                                            \
	((IFX_HPPASS_SAR_CHAN_MASK(inst) & ADC_SAMPLER_CHANNEL_GROUP(n)) ? BIT(n) : 0)

#define IFX_HPPASS_SAR_MUX_MASK(inst)                                                              \
	(IFX_HPPASS_SAR_MUX_BIT(inst, 0) | IFX_HPPASS_SAR_MUX_BIT(inst, 1) |                       \
	 IFX_HPPASS_SAR_MUX_BIT(inst, 2) | IFX_HPPASS_SAR_MUX_BIT(inst, 3))

/* A reg above 31 would truncate into the 5-bit channel_id and select another channel. */
#define IFX_HPPASS_SAR_CHAN_ID_ASSERT(node_id)                                                     \
	BUILD_ASSERT(DT_REG_ADDR(node_id) < IFX_HPPASS_SAR_USABLE_CHANNELS ||                      \
			     DT_REG_ADDR(node_id) == IFX_HPPASS_SAR_FIR0_CHANNEL ||                \
			     DT_REG_ADDR(node_id) == IFX_HPPASS_SAR_FIR1_CHANNEL,                  \
		     "SAR channel id exceeds device capacity or the Zephyr ADC API limit");

/* The sequencer child has no channel number. */
#define IFX_HPPASS_SAR_CHAN_ID_CHECK(node_id)                                                      \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, zephyr_gain),                                        \
		    (IFX_HPPASS_SAR_CHAN_ID_ASSERT(node_id)), ())

/*
 * Sequencer group parsing
 *
 * Groups hang off the "sequencer" child rather than the ADC node itself: ADC
 * children are addressed by channel number, and a group sharing that address
 * space hides the real channel from ADC_DT_SPEC_GET().
 */
#define IFX_SAR_SEQ_NODE(inst) DT_INST_CHILD(inst, sequencer)

#define IFX_GRP_FOREACH(inst, fn)                                                                  \
	COND_CODE_1(DT_NODE_EXISTS(IFX_SAR_SEQ_NODE(inst)),                                        \
		    (DT_FOREACH_CHILD_STATUS_OKAY_VARGS(IFX_SAR_SEQ_NODE(inst), fn, inst)), ())

#define IFX_GRP_DT_COUNT(inst)                                                                     \
	COND_CODE_1(DT_NODE_EXISTS(IFX_SAR_SEQ_NODE(inst)),                                        \
		    (DT_CHILD_NUM_STATUS_OKAY(IFX_SAR_SEQ_NODE(inst))), (0))

#define IFX_GRP_DT_TRIGGER(child) DT_PROP(child, infineon_trigger_source)

/* DT uses the v3 numbering; v1 encodes the AC as 9. */
#define IFX_GRP_TRIGGER(child)                                                                     \
	((IFX_GRP_DT_TRIGGER(child) == IFX_HPPASS_SAR_TRIG_AC) ? CY_HPPASS_SAR_TRIG_AC             \
							       : IFX_GRP_DT_TRIGGER(child))

#define IFX_GRP_CFG_ENTRY(child, inst)                                                             \
	[DT_REG_ADDR(child)] = {                                                                   \
		.channels = DT_PROP(child, infineon_channel_mask),                                 \
		.trigger = IFX_GRP_TRIGGER(child),                                                 \
		.samp_time_cycles = DT_PROP_OR(child, infineon_sample_time_cycles, 0),             \
		.declared = true,                                                                  \
	},

#define IFX_GRP_VALIDATE(child, inst)                                                              \
	BUILD_ASSERT(DT_REG_ADDR(child) < CY_HPPASS_SAR_GRP_NUM, "group reg must be 0-7");         \
	BUILD_ASSERT(DT_PROP(child, infineon_channel_mask) != 0,                                   \
		     "infineon,channel-mask must select at least one channel");                    \
	BUILD_ASSERT((DT_PROP(child, infineon_channel_mask) &                                      \
		      ~(IFX_HPPASS_SAR_CHAN_MASK(inst) & IFX_HPPASS_SAR_CHAN_MSK)) == 0,           \
		     "infineon,channel-mask needs an enabled channel node for every bit");         \
	BUILD_ASSERT(IN_RANGE(DT_PROP_OR(child, infineon_sample_time_cycles, 1), 1,                \
			      IFX_HPPASS_SAR_SAMP_TIME_MAX),                                       \
		     "infineon,sample-time-cycles must be 1-1024");                                \
	BUILD_ASSERT(IFX_GRP_DT_TRIGGER(child) < CY_HPPASS_SAR_TRIG_AC ||                          \
			     IFX_GRP_DT_TRIGGER(child) == IFX_HPPASS_SAR_TRIG_AC,                  \
		     "infineon,trigger-source is not available on this HPPASS revision");          \
	BUILD_ASSERT(DT_REG_ADDR(child) != 0 ||                                                    \
			     IFX_GRP_DT_TRIGGER(child) == IFX_HPPASS_SAR_TRIG_0,                   \
		     "group 0 must use IFX_HPPASS_SAR_TRIG_0, the line adc_read() pulses");

/*
 * FIFO child node fifo. The 32 words are split evenly, so the fifo-levels length
 * gives both the split mode and the per-buffer depth.
 */
#define IFX_FIFO_NODE(n)     DT_INST_CHILD(n, fifo)
#define IFX_FIFO_EXISTS(n)   DT_NODE_HAS_STATUS_OKAY(IFX_FIFO_NODE(n))
#define IFX_FIFO_NUM_BUFS(n) DT_PROP_LEN(IFX_FIFO_NODE(n), fifo_levels)
#define IFX_FIFO_DEPTH(n)    (IFX_HPPASS_SAR_FIFO_WORDS / IFX_FIFO_NUM_BUFS(n))

#define IFX_FIFO_MODE(n)                                                                           \
	(IFX_FIFO_NUM_BUFS(n) == 1   ? CY_HPPASS_FIFO_1_32                                         \
	 : IFX_FIFO_NUM_BUFS(n) == 2 ? CY_HPPASS_FIFO_2_16                                         \
				     : CY_HPPASS_FIFO_4_8)
#define IFX_FIFO_LEVEL_ENTRY(node_id, prop, idx) DT_PROP_BY_IDX(node_id, prop, idx)

/* A level of 0 means that buffer raises no watermark, so it never gets unmasked. */
#define IFX_FIFO_WM_BIT(node_id, prop, idx)                                                        \
	((DT_PROP_BY_IDX(node_id, prop, idx) > 0) ? BIT(idx) : 0)

#define IFX_FIFO_LEVELS(n)                                                                         \
	DT_FOREACH_PROP_ELEM_SEP(IFX_FIFO_NODE(n), fifo_levels, IFX_FIFO_LEVEL_ENTRY, (,))

#define IFX_FIFO_WM_MASK(n)                                                                        \
	DT_FOREACH_PROP_ELEM_SEP(IFX_FIFO_NODE(n), fifo_levels, IFX_FIFO_WM_BIT, (|))

#define IFX_FIFO_CFG_INIT(n)                                                                       \
	{                                                                                          \
		.mode = IFX_FIFO_MODE(n),                                                          \
		.num_buffers = IFX_FIFO_NUM_BUFS(n),                                               \
		.depth = IFX_FIFO_DEPTH(n),                                                        \
		.levels = {IFX_FIFO_LEVELS(n)},                                                    \
		.watermark_mask = IFX_FIFO_WM_MASK(n),                                             \
	}

#define IFX_FIFO_LEVEL_ASSERT(node_id, prop, idx)                                                  \
	BUILD_ASSERT(DT_PROP_BY_IDX(node_id, prop, idx) <=                                         \
			     (IFX_HPPASS_SAR_FIFO_WORDS / DT_PROP_LEN(node_id, prop)),             \
		     "fifo-levels entry exceeds the buffer depth for the selected split");

#define IFX_FIFO_VALIDATE(n)                                                                       \
	BUILD_ASSERT(IFX_FIFO_NUM_BUFS(n) == 1 || IFX_FIFO_NUM_BUFS(n) == 2 ||                     \
			     IFX_FIFO_NUM_BUFS(n) == 4,                                            \
		     "fifo-levels must have exactly 1, 2 or 4 entries");                           \
	DT_FOREACH_PROP_ELEM(IFX_FIFO_NODE(n), fifo_levels, IFX_FIFO_LEVEL_ASSERT)

#define IFX_FIFO_BUF_COUNT(n) COND_CODE_1(IFX_FIFO_EXISTS(n), (IFX_FIFO_NUM_BUFS(n)), (0))

#define IFX_FIFO_CHECK(n) IF_ENABLED(IFX_FIFO_EXISTS(n), (IFX_FIFO_VALIDATE(n)))

#define IFX_FIFO_CFG(n) COND_CODE_1(IFX_FIFO_EXISTS(n), (IFX_FIFO_CFG_INIT(n)), ({0}))

#define IFX_FIFO_IRQ_CONNECT(n)                                                                    \
	IF_ENABLED(DT_INST_IRQ_HAS_NAME(n, fifo), (                                                \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(n, fifo, irq),                                     \
			    DT_INST_IRQ_BY_NAME(n, fifo, priority),                                \
			    ifx_hppass_sar_adc_fifo_isr, DEVICE_DT_INST_GET(n), 0);                \
		irq_enable(DT_INST_IRQ_BY_NAME(n, fifo, irq));                                     \
	))

/*
 * Per-channel fifo-sel.  Channel nodes are the children that carry both a
 * fifo-sel and a reg; the fir nodes also have fifo-sel but no unit address.
 */
#define IFX_CHAN_FIFO_SEL_ENTRY(child)                                                             \
	COND_CODE_1(UTIL_AND(DT_NODE_HAS_PROP(child, fifo_sel), DT_NODE_HAS_PROP(child, reg)), (   \
		[DT_REG_ADDR(child)] = DT_PROP(child, fifo_sel),                                   \
	), ())

#define IFX_CHAN_FIFO_VALIDATE(child, n)                                                           \
	COND_CODE_1(UTIL_AND(DT_NODE_HAS_PROP(child, fifo_sel), DT_NODE_HAS_PROP(child, reg)), (   \
		BUILD_ASSERT(DT_PROP(child, fifo_sel) <= IFX_FIFO_BUF_COUNT(n),                    \
			     "fifo-sel selects a FIFO buffer not instantiated by fifo-levels");    \
		BUILD_ASSERT(DT_REG_ADDR(child) < CY_HPPASS_SAR_CHAN_NUM ||                        \
			     DT_PROP(child, fifo_sel) == 0,                                        \
			     "route a filter to a FIFO with fifo-sel on its fir node");            \
	), ())

/*
 * FIR child nodes fir-0 and fir-1.
 */
#define IFX_FIR_NODE(n, idx)   DT_INST_CHILD(n, fir_##idx)
#define IFX_FIR_EXISTS(n, idx) DT_NODE_HAS_STATUS_OKAY(IFX_FIR_NODE(n, idx))

#define IFX_FIR_COEF_ENTRY(node_id, prop, i) ((int16_t)DT_PROP_BY_IDX(node_id, prop, i))

/* A DT cell that does not sign-extend into 16 bits would be silently truncated. */
#define IFX_FIR_COEF_VALID(node_id, prop, i)                                                       \
	BUILD_ASSERT((int32_t)DT_PROP_BY_IDX(node_id, prop, i) ==                                  \
			     (int32_t)(int16_t)DT_PROP_BY_IDX(node_id, prop, i),                   \
		     "FIR coefficient does not fit signed 16-bit Q1.15");

#define IFX_FIR_CFG_ENTRY(n, idx)                                                                  \
	IF_ENABLED(IFX_FIR_EXISTS(n, idx), (                                                       \
		[idx] = {                                                                          \
			.input_channel = DT_PROP(IFX_FIR_NODE(n, idx), input_channel),             \
			.coef = { DT_FOREACH_PROP_ELEM_SEP(IFX_FIR_NODE(n, idx),                   \
							   coefficients,                           \
							   IFX_FIR_COEF_ENTRY, (,)) },             \
			.fifo_sel = DT_PROP(IFX_FIR_NODE(n, idx), fifo_sel),                       \
			.wait_tap_init = DT_PROP(IFX_FIR_NODE(n, idx), wait_tap_init),             \
			.result_interrupt =                                                        \
				DT_PROP(IFX_FIR_NODE(n, idx), result_interrupt),                   \
			.declared = true,                                                          \
		},                                                                                 \
	))

#define IFX_FIR_COEF_ABS(node_id, prop, i)                                                         \
	((int32_t)(int16_t)DT_PROP_BY_IDX(node_id, prop, i) < 0                                    \
		 ? -(int32_t)(int16_t)DT_PROP_BY_IDX(node_id, prop, i)                             \
		 : (int32_t)(int16_t)DT_PROP_BY_IDX(node_id, prop, i))

#define IFX_FIR_VALIDATE(n, idx)                                                                   \
	IF_ENABLED(IFX_FIR_EXISTS(n, idx), (                                                       \
		BUILD_ASSERT(DT_PROP_LEN(IFX_FIR_NODE(n, idx), coefficients) ==                    \
				     CY_HPPASS_FIR_TAP_NUM,                                        \
			     "coefficients must have exactly 16 entries");                         \
		DT_FOREACH_PROP_ELEM(IFX_FIR_NODE(n, idx), coefficients,                           \
				     IFX_FIR_COEF_VALID)                                           \
		BUILD_ASSERT(DT_FOREACH_PROP_ELEM_SEP(IFX_FIR_NODE(n, idx),                        \
						      coefficients,                                \
						      IFX_FIR_COEF_ABS, (+)) <                     \
				     IFX_HPPASS_SAR_FIR_GAIN_LIMIT,                                \
			     "coefficients gain must stay below 8");                               \
		BUILD_ASSERT(DT_PROP(IFX_FIR_NODE(n, idx), input_channel) <                        \
				     IFX_HPPASS_SAR_USABLE_CHANNELS,                               \
			     "input-channel must be a channel the ADC node describes");            \
		BUILD_ASSERT(DT_PROP(IFX_FIR_NODE(n, idx), fifo_sel) <= IFX_FIFO_BUF_COUNT(n),     \
			     "fifo-sel selects a FIFO buffer not instantiated by fifo-levels");    \
	))

/* Device instantiation */
#define IFX_HPPASS_SAR_ADC_INIT(n)                                                                 \
	DT_INST_FOREACH_CHILD_STATUS_OKAY(n, IFX_HPPASS_SAR_CHAN_ID_CHECK)                         \
	ADC_IFX_HPPASS_SAR_DRIVER_API(n);                                                          \
	IFX_GRP_FOREACH(n, IFX_GRP_VALIDATE)                                                       \
	IFX_FIFO_CHECK(n)                                                                          \
	DT_INST_FOREACH_CHILD_STATUS_OKAY_VARGS(n, IFX_CHAN_FIFO_VALIDATE, n)                      \
	IFX_FIR_VALIDATE(n, 0)                                                                     \
	IFX_FIR_VALIDATE(n, 1)                                                                     \
	static void ifx_hppass_sar_adc_config_func_##n(void);                                      \
	static const struct ifx_hppass_sar_adc_config ifx_hppass_sar_adc_config_##n = {            \
		.mfd = DEVICE_DT_GET(DT_INST_PARENT(n)),                                           \
		.ctrl_base = (mem_addr_t)DT_INST_REG_ADDR(n),                                      \
		.hppass_base = (mem_addr_t)DT_REG_ADDR(DT_INST_PARENT(n)),                         \
		.irq_func = ifx_hppass_sar_adc_config_func_##n,                                    \
		.dir_samp_en_mask = IFX_HPPASS_SAR_DIR_MASK(n),                                    \
		.mux_samp_en_mask = IFX_HPPASS_SAR_MUX_MASK(n),                                    \
		.channel_mask = IFX_HPPASS_SAR_CHAN_MASK(n),                                       \
		.vref_internal_source = DT_INST_PROP(n, ref_internal_source),                      \
		.gain_cal = DT_INST_PROP(n, gain_cal),                                             \
		.offset_cal = DT_INST_PROP(n, offset_cal),                                         \
		.linear_cal = DT_INST_PROP(n, linear_cal),                                         \
		.groups = {IFX_GRP_FOREACH(n, IFX_GRP_CFG_ENTRY)},                                 \
		.num_groups = IFX_GRP_DT_COUNT(n),                                                 \
		.fifo_enabled = IFX_FIFO_EXISTS(n),                                                \
		.fifo_irq_present = DT_INST_IRQ_HAS_NAME(n, fifo),                                 \
		.fifo_chan_id = DT_INST_PROP(n, fifo_chan_id),                                     \
		.fifo = IFX_FIFO_CFG(n),                                                           \
		.chan_fifo_sel = {DT_INST_FOREACH_CHILD_STATUS_OKAY(n, IFX_CHAN_FIFO_SEL_ENTRY)},  \
		.fir = {IFX_FIR_CFG_ENTRY(n, 0) IFX_FIR_CFG_ENTRY(n, 1)},                          \
	};                                                                                         \
	static struct ifx_hppass_sar_adc_data ifx_hppass_sar_adc_data_##n = {                      \
		ADC_CONTEXT_INIT_TIMER(ifx_hppass_sar_adc_data_##n, ctx),                          \
		ADC_CONTEXT_INIT_LOCK(ifx_hppass_sar_adc_data_##n, ctx),                           \
		ADC_CONTEXT_INIT_SYNC(ifx_hppass_sar_adc_data_##n, ctx),                           \
	};                                                                                         \
	PM_DEVICE_DT_INST_DEFINE(n, ifx_hppass_sar_adc_pm_action);                                 \
	DEVICE_DT_INST_DEFINE(n, ifx_hppass_sar_adc_init, PM_DEVICE_DT_INST_GET(n),                \
			      &ifx_hppass_sar_adc_data_##n,                                        \
			      &ifx_hppass_sar_adc_config_##n, POST_KERNEL,                         \
			      CONFIG_ADC_INFINEON_HPPASS_SAR_INIT_PRIORITY,                        \
			      &adc_ifx_hppass_sar_driver_api_##n);                                 \
	static void ifx_hppass_sar_adc_config_func_##n(void)                                       \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), ifx_hppass_sar_adc_isr,     \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
		IFX_FIFO_IRQ_CONNECT(n)                                                            \
	}

DT_INST_FOREACH_STATUS_OKAY(IFX_HPPASS_SAR_ADC_INIT)
