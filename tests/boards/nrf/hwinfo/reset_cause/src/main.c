/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/cache.h>
#include <errno.h>

#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>

#include <helpers/nrfx_reset_reason.h>

#if NRFX_RESET_REASON_HAS_SECTAMPER && defined(NRF_TAMPC)
#include <hal/nrf_gpio.h>
#include <hal/nrf_tampc.h>

#if defined(CONFIG_SOC_NRF54L15)
#define TAMPC_AS_CH0_OUT_PIN NRF_GPIO_PIN_MAP(1, 4)
#define TAMPC_AS_CH0_IN_PIN  NRF_GPIO_PIN_MAP(1, 5)
#elif defined(CONFIG_SOC_NRF54LM20A) || defined(CONFIG_SOC_NRF54LM20B) || \
	defined(CONFIG_SOC_NRF7120) || defined(CONFIG_SOC_NRF7120E)
#define TAMPC_AS_CH0_OUT_PIN NRF_GPIO_PIN_MAP(1, 5)
#define TAMPC_AS_CH0_IN_PIN  NRF_GPIO_PIN_MAP(1, 6)
#elif defined(CONFIG_SOC_NRF54LV10A)
#define TAMPC_AS_CH0_OUT_PIN NRF_GPIO_PIN_MAP(1, 5)
#define TAMPC_AS_CH0_IN_PIN  NRF_GPIO_PIN_MAP(1, 7)
#endif

#define TAMPC_ACTIVE_SHIELD_CH_MASK NRF_TAMPC_ACTIVESHIELD_CHANNEL_0_MASK

#if defined(TAMPC_AS_CH0_OUT_PIN) && defined(TAMPC_AS_CH0_IN_PIN)
#define RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST 1
#endif

#endif /* NRFX_RESET_REASON_HAS_SECTAMPER */

LOG_MODULE_REGISTER(resetreason, LOG_LEVEL_INF);

static const struct device *const my_wdt_device = DEVICE_DT_GET(DT_ALIAS(watchdog0));
static struct wdt_timeout_cfg m_cfg_wdt0;
static int my_wdt_channel;

#define NOINIT_SECTION ".noinit.test_wdt"
volatile uint32_t machine_state __attribute__((section(NOINIT_SECTION)));
volatile uint32_t supported __attribute__((section(NOINIT_SECTION)));
volatile uint32_t wdt_status __attribute__((section(NOINIT_SECTION)));
volatile uint32_t reboot_status __attribute__((section(NOINIT_SECTION)));
volatile uint32_t cpu_lockup_status __attribute__((section(NOINIT_SECTION)));
#if defined(RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST)
volatile uint32_t security_status __attribute__((section(NOINIT_SECTION)));
#endif

/* Value used to indicate that the watchdog has fired. */
#define WDT_HAS_FIRED (0x12345678U)
#define REBOOT_WAS_DONE (0x87654321U)
#define CPU_LOCKUP_WAS_DONE (0x19283746U)
#if defined(RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST)
#define SECURITY_TAMPER_WAS_DONE (0xABCDEF01U)
#endif

/* Highest value in the switch statement in the main() */
#if defined(RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST)
#define LAST_STATE (4)
#else
#define LAST_STATE (3)
#endif

static void wdt_int_cb(const struct device *wdt_dev, int channel_id)
{
	ARG_UNUSED(wdt_dev);
	ARG_UNUSED(channel_id);
	wdt_status = WDT_HAS_FIRED;

	/* Flush cache as reboot may invalidate all lines. */
	sys_cache_data_flush_range((void *) &wdt_status, sizeof(wdt_status));
}

/* Print LOG delimiter. */
static void print_bar(void)
{
	LOG_INF("===================================================================");
}

static void print_supported_reset_cause(void)
{
	int32_t ret;

	/* Store supported reset causes in global variable placed at NOINIT_SECTION. */
	ret = hwinfo_get_supported_reset_cause((uint32_t *) &supported);

	/* Print which reset causes are supported. */
	if (ret == 0) {
		LOG_INF("Supported reset causes are:");
		if (supported & RESET_PIN) {
			LOG_INF(" 0: RESET_PIN is supported");
		} else {
			LOG_INF(" 0: no support for RESET_PIN");
		}
		if (supported & RESET_SOFTWARE) {
			LOG_INF(" 1: RESET_SOFTWARE is supported");
		} else {
			LOG_INF(" 1: no support for RESET_SOFTWARE");
		}
		if (supported & RESET_BROWNOUT) {
			LOG_INF(" 2: RESET_BROWNOUT is supported");
		} else {
			LOG_INF(" 2: no support for RESET_BROWNOUT");
		}
		if (supported & RESET_POR) {
			LOG_INF(" 3: RESET_POR is supported");
		} else {
			LOG_INF(" 3: no support for RESET_POR");
		}
		if (supported & RESET_WATCHDOG) {
			LOG_INF(" 4: RESET_WATCHDOG is supported");
		} else {
			LOG_INF(" 4: no support for RESET_WATCHDOG");
		}
		if (supported & RESET_DEBUG) {
			LOG_INF(" 5: RESET_DEBUG is supported");
		} else {
			LOG_INF(" 5: no support for RESET_DEBUG");
		}
		if (supported & RESET_SECURITY) {
			LOG_INF(" 6: RESET_SECURITY is supported");
		} else {
			LOG_INF(" 6: no support for RESET_SECURITY");
		}
		if (supported & RESET_LOW_POWER_WAKE) {
			LOG_INF(" 7: RESET_LOW_POWER_WAKE is supported");
		} else {
			LOG_INF(" 7: no support for RESET_LOW_POWER_WAKE");
		}
		if (supported & RESET_CPU_LOCKUP) {
			LOG_INF(" 8: RESET_CPU_LOCKUP is supported");
		} else {
			LOG_INF(" 8: no support for RESET_CPU_LOCKUP");
		}
		if (supported & RESET_PARITY) {
			LOG_INF(" 9: RESET_PARITY is supported");
		} else {
			LOG_INF(" 9: no support for RESET_PARITY");
		}
		if (supported & RESET_PLL) {
			LOG_INF("10: RESET_PLL is supported");
		} else {
			LOG_INF("10: no support for RESET_PLL");
		}
		if (supported & RESET_CLOCK) {
			LOG_INF("11: RESET_CLOCK is supported");
		} else {
			LOG_INF("11: no support for RESET_CLOCK");
		}
		if (supported & RESET_HARDWARE) {
			LOG_INF("12: RESET_HARDWARE is supported");
		} else {
			LOG_INF("12: no support for RESET_HARDWARE");
		}
		if (supported & RESET_USER) {
			LOG_INF("13: RESET_USER is supported");
		} else {
			LOG_INF("13: no support for RESET_USER");
		}
		if (supported & RESET_TEMPERATURE) {
			LOG_INF("14: RESET_TEMPERATURE is supported");
		} else {
			LOG_INF("14: no support for RESET_TEMPERATURE");
		}
		if (supported & RESET_BOOTLOADER) {
			LOG_INF("15: RESET_BOOTLOADER is supported");
		} else {
			LOG_INF("15: no support for RESET_BOOTLOADER");
		}
		if (supported & RESET_FLASH) {
			LOG_INF("16: RESET_FLASH is supported");
		} else {
			LOG_INF("16: no support for RESET_FLASH");
		}
	} else if (ret == -ENOSYS) {
		LOG_INF("hwinfo_get_supported_reset_cause() is NOT supported");
		supported = 0;
	} else {
		LOG_ERR("hwinfo_get_supported_reset_cause() failed (ret = %d)", ret);
	}
	sys_cache_data_flush_range((void *) &supported, sizeof(supported));
	print_bar();
}

/* Print current value of reset cause. */
static void print_current_reset_cause(uint32_t *cause)
{
	int32_t ret;

	ret = hwinfo_get_reset_cause(cause);
	if (ret == 0) {
		LOG_INF("Current reset cause is:");
		if (*cause & RESET_PIN) {
			LOG_INF(" 0: reset due to RESET_PIN");
		}
		if (*cause & RESET_SOFTWARE) {
			LOG_INF(" 1: reset due to RESET_SOFTWARE");
		}
		if (*cause & RESET_BROWNOUT) {
			LOG_INF(" 2: reset due to RESET_BROWNOUT");
		}
		if (*cause & RESET_POR) {
			LOG_INF(" 3: reset due to RESET_POR");
		}
		if (*cause & RESET_WATCHDOG) {
			LOG_INF(" 4: reset due to RESET_WATCHDOG");
		}
		if (*cause & RESET_DEBUG) {
			LOG_INF(" 5: reset due to RESET_DEBUG");
		}
		if (*cause & RESET_SECURITY) {
			LOG_INF(" 6: reset due to RESET_SECURITY");
		}
		if (*cause & RESET_LOW_POWER_WAKE) {
			LOG_INF(" 7: reset due to RESET_LOW_POWER_WAKE");
		}
		if (*cause & RESET_CPU_LOCKUP) {
			LOG_INF(" 8: reset due to RESET_CPU_LOCKUP");
		}
		if (*cause & RESET_PARITY) {
			LOG_INF(" 9: reset due to RESET_PARITY");
		}
		if (*cause & RESET_PLL) {
			LOG_INF("10: reset due to RESET_PLL");
		}
		if (*cause & RESET_CLOCK) {
			LOG_INF("11: reset due to RESET_CLOCK");
		}
		if (*cause & RESET_HARDWARE) {
			LOG_INF("12: reset due to RESET_HARDWARE");
		}
		if (*cause & RESET_USER) {
			LOG_INF("13: reset due to RESET_USER");
		}
		if (*cause & RESET_TEMPERATURE) {
			LOG_INF("14: reset due to RESET_TEMPERATURE");
		}
		if (*cause & RESET_BOOTLOADER) {
			LOG_INF("15: reset due to RESET_BOOTLOADER");
		}
		if (*cause & RESET_FLASH) {
			LOG_INF("16: reset due to RESET_FLASH");
		}
	} else if (ret == -ENOSYS) {
		LOG_INF("hwinfo_get_reset_cause() is NOT supported");
		*cause = 0;
	} else {
		LOG_ERR("hwinfo_get_reset_cause() failed (ret = %d)", ret);
	}
	print_bar();
}

/* Verify that a previously detected reset cause is no longer set. */
static void test_previous_reset_cause_absent(uint32_t cause, uint32_t previous, const char *name)
{
	LOG_INF("TEST that %s is not set", name);
	if (cause & previous) {
		LOG_INF("%s is still set (cause=0x%x)", name, cause);
	} else {
		LOG_INF("PASS: %s is not set", name);
	}
	print_bar();
}

/* Clear reset cause. */
static void test_clear_reset_cause(void)
{
	int32_t ret, temp;

	ret = hwinfo_clear_reset_cause();
	if (ret == 0) {
		LOG_INF("hwinfo_clear_reset_cause() was executed");
	} else if (ret == -ENOSYS) {
		LOG_INF("hwinfo_get_reset_cause() is NOT supported");
	} else {
		LOG_ERR("hwinfo_get_reset_cause() failed (ret = %d)", ret);
	}
	print_bar();

	/* Print current value of reset causes -> expected 0 */
	print_current_reset_cause(&temp);
	LOG_INF("TEST that all reset causes were cleared");
	if (temp == 0) {
		LOG_INF("PASS: reset causes were cleared");
	} else {
		LOG_ERR("FAIL: reset case = %u while expected is 0", temp);
	}
	print_bar();
}

void test_reset_software(uint32_t cause)
{
	/* Check that reset cause from sys_reboot is detected. */
	if (supported & RESET_SOFTWARE) {
		if (reboot_status != REBOOT_WAS_DONE) {
			/* If software reset hasn't happen yet, do it. */
			reboot_status = REBOOT_WAS_DONE;
			LOG_INF("Test RESET_SOFTWARE");

			/* Flush cache as reboot may invalidate all lines. */
			sys_cache_data_flush_range((void *) &machine_state, sizeof(machine_state));
			sys_cache_data_flush_range((void *) &reboot_status, sizeof(reboot_status));
			sys_reboot(SYS_REBOOT_COLD);
		} else {
			/* Software reset was done */
			LOG_INF("TEST that RESET_SOFTWARE was detected");
			if (cause & RESET_SOFTWARE) {
				LOG_INF("PASS: RESET_SOFTWARE detected");
				print_bar();
				test_previous_reset_cause_absent(cause, RESET_PIN, "RESET_PIN");
				/* Check RESET_SOFTWARE can be cleared */
				test_clear_reset_cause();
			} else {
				LOG_ERR("FAIL: RESET_SOFTWARE not set");
				print_bar();
			}
			/* Cleanup */
			reboot_status = 0;
			sys_cache_data_flush_range((void *) &reboot_status, sizeof(reboot_status));
		}
	}
}

void test_reset_watchdog(uint32_t cause)
{
	int32_t ret;

	/* Check that reset cause from expired watchdog is detected. */
	if (supported & RESET_WATCHDOG) {
		if (wdt_status != WDT_HAS_FIRED) {
			/* If watchdog hasn't fired yet, configure it do so. */
			uint32_t watchdog_window = 2000U;

			if (!device_is_ready(my_wdt_device)) {
				LOG_ERR("WDT device %s is not ready", my_wdt_device->name);
				return;
			}

			m_cfg_wdt0.callback = wdt_int_cb;
			m_cfg_wdt0.flags = WDT_FLAG_RESET_SOC;
			m_cfg_wdt0.window.max = watchdog_window;
			m_cfg_wdt0.window.min = 0U;
			my_wdt_channel = wdt_install_timeout(my_wdt_device, &m_cfg_wdt0);
			if (my_wdt_channel < 0) {
				LOG_ERR("wdt_install_timeout() returned %d", my_wdt_channel);
				return;
			}

			ret = wdt_setup(my_wdt_device, WDT_OPT_PAUSE_HALTED_BY_DBG);
			if (ret < 0) {
				LOG_ERR("wdt_setup() returned %d", ret);
				return;
			}

			/* Flush cache as reboot may invalidate all lines. */
			sys_cache_data_flush_range((void *) &machine_state, sizeof(machine_state));
			LOG_INF("Watchdog shall fire in ~%u milliseconds", watchdog_window);
			print_bar();
			k_sleep(K_FOREVER);
		} else {
			/* Watchdog has fired. */
			LOG_INF("TEST that RESET_WATCHDOG was detected");
			if (cause & RESET_WATCHDOG) {
				LOG_INF("PASS: RESET_WATCHDOG detected");
				print_bar();
				test_previous_reset_cause_absent(cause, RESET_SOFTWARE,
					"RESET_SOFTWARE");
				/* Check RESET_WATCHDOG can be cleared */
				test_clear_reset_cause();
			} else {
				LOG_ERR("FAIL: RESET_WATCHDOG not set");
				print_bar();
			}
			/* Cleanup */
			wdt_status = 0;
			sys_cache_data_flush_range((void *) &wdt_status, sizeof(wdt_status));
		}
	}
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *pEsf)
{
	LOG_INF("%s(%d)", __func__, reason);
	LOG_PANIC();

	/* Assert inside Assert handler - shall result in reset due to cpu lockup. */
	__ASSERT(0, "Intentionally failed assert inside kernel panic");
}

#if defined(RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST)

static void tampc_active_shield_configure_pins(void)
{
	nrf_gpio_cfg(TAMPC_AS_CH0_OUT_PIN, NRF_GPIO_PIN_DIR_OUTPUT,
		     NRF_GPIO_PIN_INPUT_DISCONNECT, NRF_GPIO_PIN_NOPULL,
		     NRF_GPIO_PIN_S0D1, NRF_GPIO_PIN_NOSENSE);
	nrf_gpio_cfg(TAMPC_AS_CH0_IN_PIN, NRF_GPIO_PIN_DIR_INPUT,
		     NRF_GPIO_PIN_INPUT_CONNECT, NRF_GPIO_PIN_PULLDOWN,
		     NRF_GPIO_PIN_S0S1, NRF_GPIO_PIN_NOSENSE);
}

static void tampc_active_shield_arm_at_runtime(void)
{
	tampc_active_shield_configure_pins();

	nrf_tampc_detector_status_clear(NRF_TAMPC, NRF_TAMPC_DETECTOR_ACTIVE_SHIELD);

	nrf_tampc_protector_ctrl_value_set(NRF_TAMPC, NRF_TAMPC_PROTECT_RESETEN_EXT, true);
	nrf_tampc_protector_ctrl_value_set(NRF_TAMPC, NRF_TAMPC_PROTECT_ACTIVE_SHIELD, true);
	nrf_tampc_activeshield_channel_enable(NRF_TAMPC, TAMPC_ACTIVE_SHIELD_CH_MASK);
}

static void tampc_active_shield_disarm_runtime(void)
{
	nrf_tampc_activeshield_channel_disable(NRF_TAMPC, TAMPC_ACTIVE_SHIELD_CH_MASK);
	nrf_tampc_protector_ctrl_value_set(NRF_TAMPC, NRF_TAMPC_PROTECT_ACTIVE_SHIELD, false);
	nrf_tampc_protector_ctrl_value_set(NRF_TAMPC, NRF_TAMPC_PROTECT_RESETEN_EXT, false);
}

void test_reset_security_tampc(uint32_t cause)
{
	if (security_status != SECURITY_TAMPER_WAS_DONE) {
		security_status = SECURITY_TAMPER_WAS_DONE;
		LOG_INF("Test RESET_SECURITY from TAMPC active shield");

		sys_cache_data_flush_range((void *)&machine_state, sizeof(machine_state));
		sys_cache_data_flush_range((void *)&security_status, sizeof(security_status));

		LOG_INF("Active shield tamper shall trigger reset");
		print_bar();
		k_msleep(50);
		tampc_active_shield_arm_at_runtime();
		k_sleep(K_FOREVER);
	} else {
		LOG_INF("TEST that RESET_SECURITY was detected");
		if (cause & RESET_SECURITY) {
			LOG_INF("PASS: RESET_SECURITY detected");
			print_bar();
			test_previous_reset_cause_absent(cause, RESET_CPU_LOCKUP, "RESET_CPU_LOCKUP");
			test_clear_reset_cause();
		} else {
			LOG_ERR("FAIL: RESET_SECURITY not set");
			print_bar();
		}

		tampc_active_shield_disarm_runtime();
		security_status = 0;
		sys_cache_data_flush_range((void *)&security_status, sizeof(security_status));
	}
}
#endif /* RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST */

void test_reset_cpu_lockup(uint32_t cause)
{
	/* Check that reset cause from cpu lockup is detected. */
	if (supported & RESET_CPU_LOCKUP) {
		if (cpu_lockup_status != CPU_LOCKUP_WAS_DONE) {
			/* If reset due to cpu lockup hasn't happen yet, do it. */
			cpu_lockup_status = CPU_LOCKUP_WAS_DONE;
			LOG_INF("Test RESET_CPU_LOCKUP");

			/* Flush cache as reboot may invalidate all lines. */
			sys_cache_data_flush_range((void *) &machine_state, sizeof(machine_state));
			sys_cache_data_flush_range((void *) &cpu_lockup_status,
				sizeof(cpu_lockup_status));
			__ASSERT(0, "Intentionally failed assertion");
		} else {
			/* Reset due to CPU Lockup was done */
			LOG_INF("TEST that RESET_CPU_LOCKUP was detected");
			if (cause & RESET_CPU_LOCKUP) {
				LOG_INF("PASS: RESET_CPU_LOCKUP detected");
				print_bar();
				test_previous_reset_cause_absent(cause, RESET_WATCHDOG,
					"RESET_WATCHDOG");
				/* Check RESET_CPU_LOCKUP can be cleared */
				test_clear_reset_cause();
			} else {
				LOG_ERR("FAIL: RESET_CPU_LOCKUP not set");
				print_bar();
			}
			/* Cleanup */
			cpu_lockup_status = 0;
			sys_cache_data_flush_range((void *) &cpu_lockup_status,
				sizeof(cpu_lockup_status));
		}
	}
}

int main(void)
{
	uint32_t cause;

	LOG_INF("HW Info reset reason test on %s", CONFIG_BOARD_TARGET);
	if (wdt_status == WDT_HAS_FIRED) {
		LOG_INF("This boot is due to expected watchdog reset");
	}
	if (reboot_status == REBOOT_WAS_DONE) {
		LOG_INF("This boot is due to expected software reset");
	}
	if (cpu_lockup_status == CPU_LOCKUP_WAS_DONE) {
		LOG_INF("This boot is due to expected cpu lockup reset");
	}
#if defined(RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST)
	if (security_status == SECURITY_TAMPER_WAS_DONE) {
		LOG_INF("This boot is due to expected active shield reset");
	}
#endif
	print_bar();

	/* Test relies on REST_PIN to correctly start. */
	print_current_reset_cause(&cause);
	if (cause & RESET_PIN) {
		LOG_INF("TEST that RESET_PIN was detected");
		LOG_INF("PASS: RESET_PIN detected");
		print_bar();
		/* Check RESET_PIN can be cleared */
		test_clear_reset_cause();
		machine_state = 0;
		reboot_status = 0;
		wdt_status = 0;
		cpu_lockup_status = 0;
#if defined(RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST)
		security_status = 0;
#endif
	}

	while (machine_state <= LAST_STATE) {
		LOG_DBG("machine_state = %u", machine_state);
		LOG_DBG("reboot_status = %u", reboot_status);
		LOG_DBG("wdt_status = %u", wdt_status);
		LOG_DBG("cpu_lockup_status = %u", cpu_lockup_status);

		switch (machine_state) {
		case 0: /* Print (an store) which reset causes are supported. */
			print_supported_reset_cause();
			machine_state++;
			break;
		case 1: /* Test RESET_SOFTWARE. */
			test_reset_software(cause);
			machine_state++;
		case 2: /* Test RESET_WATCHDOG. */
			test_reset_watchdog(cause);
			machine_state++;
		case 3: /* Test CPU_LOCKUP. */
			test_reset_cpu_lockup(cause);
			machine_state++;
#if defined(RUN_TAMPC_ACTIVE_SHIELD_RESET_TEST)
		case 4: /* Test RESET_SECURITY (TAMPC active shield). */
			test_reset_security_tampc(cause);
			machine_state++;
#endif
		}
	}

	LOG_INF("All tests done");
	return 0;
}
