/*
 * Copyright (c) 2020 Mohamed ElShahawi.
 * Copyright (c) 2021-2025 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Clock implementation for SoCs whose slow and CPU clocks are managed
 * through the PMU and LP_CLKRST peripherals: ESP32-C5, ESP32-C6,
 * ESP32-C61, ESP32-H2, ESP32-P4 and ESP32-S31.
 */

#include "clock_control_esp32_priv.h"

#include <zephyr/irq.h>
#include <zephyr/logging/log.h>

#include <esp_private/esp_clk_utils.h>

LOG_MODULE_DECLARE(clock_control, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#if defined(CONFIG_SOC_SERIES_ESP32P4)
BUILD_ASSERT(DT_PROP(DT_INST(0, espressif_esp32_clock), slow_clk_src) !=
		     ESP32_RTC_SLOW_CLK_32K_EXT_OSC,
	     "ESP32-P4 has no external 32 kHz oscillator input");
#elif defined(CONFIG_SOC_SERIES_ESP32S31)
BUILD_ASSERT((DT_PROP(DT_INST(0, espressif_esp32_clock), slow_clk_src) ==
	      ESP32_RTC_SLOW_CLK_SRC_RC_SLOW) ||
		     (DT_PROP(DT_INST(0, espressif_esp32_clock), slow_clk_src) ==
		      ESP32_RTC_SLOW_CLK_SRC_XTAL32K),
	     "ESP32-S31 RTC slow clock source must be RC_SLOW or XTAL32K");
#endif

int esp32_select_rtc_slow_clk(uint8_t slow_clk, bool fallback)
{
	soc_rtc_slow_clk_src_t rtc_slow_clk_src = slow_clk;
	soc_clk_freq_calculation_src_t cal_clk_32k = CLK_CAL_32K_XTAL;
	bool clk_32k_src = (rtc_slow_clk_src == ESP32_RTC_SLOW_CLK_SRC_XTAL32K);
	uint32_t cal_val = 0;
	/* number of times to repeat 32k XTAL calibration
	 * before giving up and switching to the internal RC
	 */
	int retry_32k_xtal = CONFIG_CLOCK_CONTROL_ESP32_RTC_XTAL_CAL_RETRY;
	bool revoke_32k = false;

#if defined(CONFIG_SOC_SERIES_ESP32P4)
	if (slow_clk == ESP32_RTC_SLOW_CLK_32K_EXT_OSC) {
		return -ENOTSUP;
	}
#elif defined(CONFIG_SOC_SERIES_ESP32S31)
	if ((slow_clk != ESP32_RTC_SLOW_CLK_SRC_RC_SLOW) &&
	    (slow_clk != ESP32_RTC_SLOW_CLK_SRC_XTAL32K)) {
		return -ENOTSUP;
	}
#else
	if (slow_clk == ESP32_RTC_SLOW_CLK_32K_EXT_OSC) {
		rtc_slow_clk_src = SOC_RTC_SLOW_CLK_SRC_OSC_SLOW;
	}

	if (rtc_slow_clk_src == SOC_RTC_SLOW_CLK_SRC_OSC_SLOW) {
		cal_clk_32k = CLK_CAL_32K_OSC_SLOW;
		clk_32k_src = true;
	}
#endif

	/*
	 * RTC slow clock calibration uses TIMG0 to count XTAL cycles.
	 * Ensure TIMG0 bus clock is enabled before calibration.
	 */
	_timg_ll_enable_bus_clock(0, true);
	_timg_ll_reset_register(0);
	do {
		if (clk_32k_src) {
			/* 32k XTAL oscillator or external 32k clock needs to be enabled and
			 * running before it can be used. Hardware doesn't have a direct way
			 * of checking if it is running. Here we use rtc_clk_cal function to
			 * count the number of main XTAL cycles in the given number of 32k
			 * clock cycles. If the 32k clock has not started up, calibration
			 * will time out, returning 0.
			 */
			LOG_DBG("waiting for 32k oscillator to start up");
			if (rtc_slow_clk_src == ESP32_RTC_SLOW_CLK_SRC_XTAL32K) {
				rtc_clk_32k_enable(true);
			}
#if !defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32S31)
			else {
				rtc_clk_32k_enable_external();
			}
#endif
			/* When CLOCK_CONTROL_ESP32_RTC_CLK_CAL_CYCLES is set to 0, clock
			 * calibration will not be performed at startup.
			 */
			if (CONFIG_CLOCK_CONTROL_ESP32_RTC_CLK_CAL_CYCLES > 0) {
				cal_val =
					rtc_clk_cal(cal_clk_32k,
						    CONFIG_CLOCK_CONTROL_ESP32_RTC_CLK_CAL_CYCLES);
				if (cal_val != 0) {
					/* calibration succeeded */
				} else if (retry_32k_xtal > 0) {
					retry_32k_xtal--;
					continue;
				} else if (!fallback) {
					LOG_ERR("32 kHz clock not found");
					return -ENODEV;
				} else {
					LOG_WRN("32 kHz clock not found, switching to internal RC");
					rtc_slow_clk_src = SOC_RTC_SLOW_CLK_SRC_RC_SLOW;
					clk_32k_src = false;
					revoke_32k = true;
				}
			}
#if defined(CONFIG_SOC_SERIES_ESP32C6) || defined(CONFIG_SOC_SERIES_ESP32H2) ||                    \
	defined(CONFIG_SOC_SERIES_ESP32P4)
		} else if (rtc_slow_clk_src == SOC_RTC_SLOW_CLK_SRC_RC32K) {
			rtc_clk_rc32k_enable(true);
		} else {
			/* no action for other slow clock sources */
		}
#else
		}
#endif
		rtc_clk_slow_src_set(rtc_slow_clk_src);

		if (revoke_32k) {
			if (cal_clk_32k == CLK_CAL_32K_XTAL) {
				rtc_clk_32k_enable(false);
			}
#if !defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32S31)
			else {
				rtc_clk_32k_disable_external();
			}
#endif
			revoke_32k = false;
		}

		/*
		 * The source enums differ per SoC (ESP32-C5, ESP32-C61 and
		 * ESP32-S31 have no RC32K, ESP32-P4 and ESP32-S31 have no
		 * OSC_SLOW), so each term is computed under the SoC guard
		 * where its enum exists.
		 */
		bool xpd_xtal32k = (rtc_slow_clk_src == ESP32_RTC_SLOW_CLK_SRC_XTAL32K);
		bool xpd_rc32k = false;

#if !defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32S31)
		xpd_xtal32k |= (rtc_slow_clk_src == SOC_RTC_SLOW_CLK_SRC_OSC_SLOW);
#endif
#if !defined(CONFIG_SOC_SERIES_ESP32C5) && !defined(CONFIG_SOC_SERIES_ESP32C61) &&                 \
	!defined(CONFIG_SOC_SERIES_ESP32S31)
		xpd_rc32k = (rtc_slow_clk_src == SOC_RTC_SLOW_CLK_SRC_RC32K);
#endif

		pmu_lp_power_t lp_clk_power = {
			.xpd_xtal32k = xpd_xtal32k,
			.xpd_rc32k = xpd_rc32k,
			.xpd_fosc = 1,
			.pd_osc = 0,
		};
		pmu_ll_lp_set_clk_power(&PMU, PMU_MODE_LP_ACTIVE, lp_clk_power.val);

		if (CONFIG_CLOCK_CONTROL_ESP32_RTC_CLK_CAL_CYCLES > 0) {
			cal_val = rtc_clk_cal(CLK_CAL_RTC_SLOW,
					      CONFIG_CLOCK_CONTROL_ESP32_RTC_CLK_CAL_CYCLES);
		} else {
			const uint64_t cal_dividend = (1ULL << RTC_CLK_CAL_FRACT) * 1000000ULL;

			cal_val = (uint32_t)(cal_dividend / rtc_clk_slow_freq_get_hz());
		}
	} while (cal_val == 0);

	LOG_DBG("RTC_SLOW_CLK calibration value: %d", cal_val);

	esp_clk_slowclk_cal_set(cal_val);

	return 0;
}

void esp32_select_rtc_fast_clk(uint8_t fast_clk)
{
	rtc_clk_fast_src_set(fast_clk);

#if SOC_CLK_LP_FAST_SUPPORT_XTAL
	if (fast_clk == SOC_RTC_FAST_CLK_SRC_XTAL) {
		esp_sleep_sub_mode_config(ESP_SLEEP_RTC_FAST_USE_XTAL_MODE, true);
	}
#endif
}

static bool clock_init_done;

static void esp32_cpu_clock_init(const struct esp32_cpu_clock_config *cpu_cfg)
{
	rtc_clk_config_t rtc_clk_cfg = RTC_CLK_CONFIG_DEFAULT();

	rtc_clk_cfg.xtal_freq = cpu_cfg->xtal_freq;
	rtc_clk_cfg.cpu_freq_mhz = cpu_cfg->cpu_freq;

	_regi2c_ctrl_ll_master_enable_clock(true);

	/* clang-format off */
#if defined(CONFIG_SOC_SERIES_ESP32C5) || defined(CONFIG_SOC_SERIES_ESP32C6) ||                   \
	defined(CONFIG_SOC_SERIES_ESP32C61)
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_SCK_DCAP, rtc_clk_cfg.slow_clk_dcap);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_ENIF_RTC_DREG, 1);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_ENIF_DIG_DREG, 1);
#elif defined(CONFIG_SOC_SERIES_ESP32S31)
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_SCK_DCAP, rtc_clk_cfg.slow_clk_dcap);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_ENIF_RTC_DREG, 1);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_ENIF_DIG_DREG, 1);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_XPD_RTC_REG, 0);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_XPD_DIG_REG, 0);
#elif defined(CONFIG_SOC_SERIES_ESP32P4)
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_SCK_DCAP, rtc_clk_cfg.slow_clk_dcap);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_FORCE_RTC_DREG, 1);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_FORCE_DIG_DREG, 1);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_XPD_RTC_REG, 0);
	REGI2C_WRITE_MASK(I2C_DIG_REG, I2C_DIG_REG_XPD_DIG_REG, 0);
	REGI2C_WRITE_MASK(I2C_BIAS, I2C_BIAS_OR_FORCE_XPD_CK, 0);
	REGI2C_WRITE_MASK(I2C_BIAS, I2C_BIAS_OR_FORCE_XPD_REF_OUT_BUF, 0);
	REGI2C_WRITE_MASK(I2C_BIAS, I2C_BIAS_OR_FORCE_XPD_IPH, 0);
	REGI2C_WRITE_MASK(I2C_BIAS, I2C_BIAS_OR_FORCE_XPD_VGATE_BUF, 0);
#elif defined(CONFIG_SOC_SERIES_ESP32H2)
	REGI2C_WRITE_MASK(I2C_PMU, I2C_PMU_OC_SCK_DCAP, rtc_clk_cfg.slow_clk_dcap);
	REGI2C_WRITE_MASK(I2C_PMU, I2C_PMU_EN_I2C_RTC_DREG, 0);
	REGI2C_WRITE_MASK(I2C_PMU, I2C_PMU_EN_I2C_DIG_DREG, 0);
#endif
	/* clang-format on */

#if defined(CONFIG_SOC_SERIES_ESP32S31)
	REG_SET_FIELD(LP_AONCLKRST_FOSC_DFREQ_REG, LP_AONCLKRST_FOSC_DFREQ,
		      rtc_clk_cfg.clk_8m_dfreq);
#else
	REG_SET_FIELD(LP_CLKRST_FOSC_CNTL_REG, LP_CLKRST_FOSC_DFREQ, rtc_clk_cfg.clk_8m_dfreq);
#endif
#if !defined(CONFIG_SOC_SERIES_ESP32C5) && !defined(CONFIG_SOC_SERIES_ESP32C61) &&                 \
	!defined(CONFIG_SOC_SERIES_ESP32S31)
	REG_SET_FIELD(LP_CLKRST_RC32K_CNTL_REG, LP_CLKRST_RC32K_DFREQ, rtc_clk_cfg.rc32k_dfreq);
#endif

	/*
	 * When PVT is enabled, esp_rtc_init() -> pmu_init() already
	 * hands DBIAS control to PVT (DBIAS_SEL=0) and enables dynamic
	 * tracking. Taking it back to PMU here stops PVT from updating
	 * the RO HP/LP DBIAS_VOL fields, causing pvt_func_enable(false)
	 * at sleep entry to read stale values (0) and write an invalid
	 * regulator bias which brown-outs the core.
	 */
#if !defined(CONFIG_SOC_FAMILY_ESPRESSIF_ENABLE_PVT) && !defined(CONFIG_SOC_SERIES_ESP32S31)
	uint32_t hp_cali_dbias = get_act_hp_dbias();
	uint32_t lp_cali_dbias = get_act_lp_dbias();

#if !defined(CONFIG_SOC_SERIES_ESP32H2)
	SET_PERI_REG_MASK(PMU_HP_ACTIVE_HP_REGULATOR0_REG, PMU_DIG_REGULATOR0_DBIAS_SEL);
#endif

	SET_PERI_REG_BITS(PMU_HP_ACTIVE_HP_REGULATOR0_REG, PMU_HP_ACTIVE_HP_REGULATOR_DBIAS,
			  hp_cali_dbias, PMU_HP_ACTIVE_HP_REGULATOR_DBIAS_S);
	SET_PERI_REG_BITS(PMU_HP_MODEM_HP_REGULATOR0_REG, PMU_HP_MODEM_HP_REGULATOR_DBIAS,
			  hp_cali_dbias, PMU_HP_MODEM_HP_REGULATOR_DBIAS_S);
	SET_PERI_REG_BITS(PMU_HP_SLEEP_LP_REGULATOR0_REG, PMU_HP_SLEEP_LP_REGULATOR_DBIAS,
			  lp_cali_dbias, PMU_HP_SLEEP_LP_REGULATOR_DBIAS_S);
#endif /* !CONFIG_SOC_FAMILY_ESPRESSIF_ENABLE_PVT && !CONFIG_SOC_SERIES_ESP32S31 */

#if !defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32S31)
	clk_ll_rc_fast_tick_conf();
#endif
	esp_rom_output_tx_wait_idle(0);
#if !defined(CONFIG_SOC_SERIES_ESP32C5) && !defined(CONFIG_SOC_SERIES_ESP32C61) &&                 \
	!defined(CONFIG_SOC_SERIES_ESP32S31)
	rtc_clk_xtal_freq_update(rtc_clk_cfg.xtal_freq);
#endif

#if defined(CONFIG_SOC_SERIES_ESP32C6)
	clk_ll_mspi_fast_set_hs_divider(6);
#endif
}

int esp32_cpu_clock_configure(const struct esp32_cpu_clock_config *cpu_cfg)
{
	rtc_cpu_freq_config_t old_config;
	rtc_cpu_freq_config_t new_config;
	bool ret;

	if (!clock_init_done) {
		esp32_cpu_clock_init(cpu_cfg);
		clock_init_done = true;
	}

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART)
	esp_rom_output_tx_wait_idle(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM);

	if (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_XTAL) {
		uart_ll_set_sclk(UART_LL_GET_HW(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM),
				 UART_SCLK_XTAL);
		uart_ll_set_baudrate(UART_LL_GET_HW(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM),
				     CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_BAUDRATE,
				     cpu_cfg->xtal_freq * MHZ(1));
		esp_rom_output_tx_wait_idle(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM);
	}
#endif

	rtc_clk_cpu_freq_get_config(&old_config);

	ret = rtc_clk_cpu_freq_mhz_to_config(cpu_cfg->cpu_freq, &new_config);
#if defined(CONFIG_SOC_SERIES_ESP32C5)
	/*
	 * C5 DT binding values (ESP32_CPU_CLK_SRC_*) don't match HAL
	 * enums (SOC_CPU_CLK_SRC_*). Map each DT value to its HAL
	 * equivalent(s) for validation.
	 */
	if (!ret || (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL
			     ? (new_config.source != SOC_CPU_CLK_SRC_PLL_F160M &&
				new_config.source != SOC_CPU_CLK_SRC_PLL_F240M)
			     : (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_XTAL
					? (new_config.source != SOC_CPU_CLK_SRC_XTAL)
					: (cpu_cfg->clk_src != ESP32_CLK_SRC_RC_FAST ||
					   new_config.source != SOC_CPU_CLK_SRC_RC_FAST)))) {
#elif defined(CONFIG_SOC_SERIES_ESP32C61)
	/* C61 DT binding values (ESP32_CPU_CLK_SRC_*) don't match HAL
	 * enums (SOC_CPU_CLK_SRC_*). C61 PLL is fixed at 160 MHz
	 * (PLL_F160M); map each DT value to its HAL equivalent.
	 */
	if (!ret || (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL
			     ? (new_config.source != SOC_CPU_CLK_SRC_PLL_F160M)
			     : (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_XTAL
					? (new_config.source != SOC_CPU_CLK_SRC_XTAL)
					: (cpu_cfg->clk_src != ESP32_CLK_SRC_RC_FAST ||
					   new_config.source != SOC_CPU_CLK_SRC_RC_FAST)))) {
#elif defined(CONFIG_SOC_SERIES_ESP32S31)
	/* The PLL marker covers CPLL (80/160/320 MHz) and PLL_F240M (240 MHz) */
	if (!ret || (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL
			     ? (new_config.source != SOC_CPU_CLK_SRC_CPLL &&
				new_config.source != SOC_CPU_CLK_SRC_PLL_F240M)
			     : (new_config.source != cpu_cfg->clk_src))) {
#elif defined(CONFIG_SOC_SERIES_ESP32P4)
	/*
	 * P4 uses CPLL as its PLL source.
	 * The DT binding uses ESP32_CPU_CLK_SRC_PLL (1) as a generic PLL marker.
	 */
	if (!ret ||
	    (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL ? (new_config.source != SOC_CPU_CLK_SRC_CPLL)
						       : (new_config.source != cpu_cfg->clk_src))) {
#else
	if (!ret || (new_config.source != cpu_cfg->clk_src)) {
#endif
		LOG_ERR("invalid CPU frequency value");
		return -EINVAL;
	}

#if !defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32S31)
	bool keep_pll = (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_XTAL);

	if (keep_pll) {
		rtc_clk_bbpll_add_consumer();
	}
#endif

#if defined(CONFIG_SOC_SERIES_ESP32C6) || defined(CONFIG_SOC_SERIES_ESP32C61)
	if (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL) {
#if !defined(CONFIG_SOC_SERIES_ESP32C61)
		clk_ll_mspi_fast_set_hs_divider(6);
#endif
		/*
		 * Use the PLL-derived I2C analog master clock, like the
		 * vendor bootloader (bootloader_hardware_init()): on the C6
		 * and C61 the BBPLL is alive on every boot path, since the
		 * ROM needs it for USB-Serial-JTAG and esp_restart()
		 * deliberately keeps it running. The XTAL-side source
		 * (sel_160m = 0) is routed through modem_lpcon state that
		 * esp_system_reset_modules_on_exit() resets at shutdown and
		 * the ROM's soft-boot path does not restore, so after a
		 * software reset the BBPLL calibration in
		 * rtc_clk_bbpll_configure() polls a clockless status
		 * register forever (pre-console boot hang until power
		 * cycle).
		 */
		regi2c_ctrl_ll_master_configure_clock();
	}
#endif

	unsigned int key = irq_lock();

#if defined(CONFIG_SOC_SERIES_ESP32C6)
	/* Leave the divided XTAL clock before the BBPLL is recalibrated */
	if (new_config.source == SOC_CPU_CLK_SRC_PLL && old_config.source == SOC_CPU_CLK_SRC_XTAL &&
	    old_config.div > 1) {
		rtc_cpu_freq_config_t xtal_config;

		if (rtc_clk_cpu_freq_mhz_to_config(cpu_cfg->xtal_freq, &xtal_config)) {
			rtc_clk_cpu_freq_set_config(&xtal_config);
		}
	}
#endif

	/* Enter the MSPI speed mode for XTAL, which the switch may pass through */
	esp_clk_utils_mspi_speed_mode_sync_before_cpu_freq_switching(cpu_cfg->xtal_freq,
								     cpu_cfg->xtal_freq);
	rtc_clk_cpu_freq_set_config(&new_config);
	esp_clk_utils_mspi_speed_mode_sync_after_cpu_freq_switching(new_config.source_freq_mhz,
								    new_config.freq_mhz);

	esp_cpu_set_cycle_count((uint64_t)esp_cpu_get_cycle_count() * cpu_cfg->cpu_freq /
				old_config.freq_mhz);
	irq_unlock(key);

#if defined(CONFIG_SOC_SERIES_ESP32C6) || defined(CONFIG_SOC_SERIES_ESP32C61)
	if (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL) {
		regi2c_ctrl_ll_master_configure_clock();
	}
#endif

#if !defined(CONFIG_SOC_SERIES_ESP32P4) && !defined(CONFIG_SOC_SERIES_ESP32S31)
	if (keep_pll) {
		rtc_clk_bbpll_remove_consumer();
	}
#endif

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART)
#if defined(CONFIG_SOC_SERIES_ESP32C61)
	/* On C61 the BBPLL (and thus PLL_F80M) is transiently disabled later in
	 * boot - e.g. the ocode calibration in pmu_init calls
	 * rtc_clk_cpu_freq_set_xtal() which runs rtc_clk_bbpll_disable(). If the
	 * console UART were clocked from PLL_F80M, its TX would stall the moment
	 * the PLL drops. Clock the console UART from XTAL, which is always on, so
	 * uart_ll_update() completes and TX never stalls.
	 */
	if (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL) {
		uart_ll_set_sclk(UART_LL_GET_HW(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM),
				 UART_SCLK_XTAL);
		uart_ll_set_baudrate(UART_LL_GET_HW(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM),
				     CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_BAUDRATE,
				     cpu_cfg->xtal_freq * MHZ(1));
	}
#elif defined(CONFIG_SOC_SERIES_ESP32P4)
	if (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL) {
		/*
		 * The ROM selects XTAL as the console UART source, and XTAL
		 * is independent of the CPU/PLL frequency. Keep the console
		 * on XTAL across the CPU clock change instead of re-sourcing
		 * it to PLL_F80M: that reference clock is later gated by
		 * esp_perip_clk_init(), which would leave the console
		 * without a clock and stall the first transmit.
		 */
		uint32_t uart_sclk_freq = (uint32_t)rtc_clk_xtal_freq_get() * MHZ(1);

		uart_ll_set_sclk(UART_LL_GET_HW(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM),
				 UART_SCLK_XTAL);
		uart_ll_set_baudrate(UART_LL_GET_HW(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM),
				     CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_BAUDRATE,
				     uart_sclk_freq);
	}
#else
	if (cpu_cfg->clk_src == ESP32_CPU_CLK_SRC_PLL) {
		uint32_t uart_sclk_freq;

		esp_clk_tree_src_get_freq_hz(
			UART_SCLK_DEFAULT, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &uart_sclk_freq);
#if defined(CONFIG_SOC_SERIES_ESP32C5)
		esp_clk_tree_enable_src(UART_SCLK_DEFAULT, true);
#endif
		uart_ll_set_sclk(UART_LL_GET_HW(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM),
				 UART_SCLK_DEFAULT);
		uart_ll_set_baudrate(UART_LL_GET_HW(CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_NUM),
				     CONFIG_SOC_FAMILY_ESPRESSIF_CONSOLE_UART_BAUDRATE,
				     uart_sclk_freq);
	}
#endif
#endif
	return 0;
}
