# Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
# SPDX-License-Identifier: Apache-2.0

if SOC_FAMILY_ESPRESSIF

menu "Espressif PM Config"

config SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP
	bool "Power down CPU in light sleep"
	depends on SOC_FAMILY_ESPRESSIF_PM_SUPPORT_CPU_PD
	select SOC_ESP32S3_PM_RESTORE_CACHE_TAGMEM_AFTER_LIGHT_SLEEP if SOC_ESP32S3_DATA_CACHE_16KB
	default y
	help
	  Allow the CPU power domain to switch off in light sleep. Hardware
	  saves and restores the CPU context so application code does not
	  need to handle the transition explicitly.

	  A small amount of internal memory is used for the retention image.
	  Light-sleep current is reduced compared to keeping the CPU domain on.

choice SOC_FAMILY_ESPRESSIF_PM_CPU_RETENTION_STRATEGY
	prompt "Retentive memory allocation strategy for light sleep"
	depends on SOC_FAMILY_ESPRESSIF_PM_CPU_RETENTION_BY_SW
	depends on SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP
	default SOC_FAMILY_ESPRESSIF_PM_CPU_RETENTION_DYNAMIC

config SOC_FAMILY_ESPRESSIF_PM_CPU_RETENTION_DYNAMIC
	bool "Dynamically allocate memory"
	help
	  Allocate retention data when preparing to enter light sleep.

config SOC_FAMILY_ESPRESSIF_PM_CPU_RETENTION_STATIC
	bool "Statically allocate memory"
	help
	  Pre-allocate all required retention memory during system initialization.

endchoice

config SOC_ESP32S3_PM_RESTORE_CACHE_TAGMEM_AFTER_LIGHT_SLEEP
	bool "Restore I/D-cache tag memory after CPU power-down light sleep"
	depends on SOC_SERIES_ESP32S3 && SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP
	default y
	help
	  Cache tag memory and the CPU share the CPU power domain. When enabled,
	  tag RAM is backed up to internal RAM before sleep and restored on wake so
	  cached external memory stays valid across light sleep.

	  When disabled, the D-cache is write-back before sleep and invalidated
	  after wake; external memory accesses miss in cache until repopulated.

config SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP
	bool "Power down digital peripherals in light sleep (EXPERIMENTAL)"
	depends on SOC_FAMILY_ESPRESSIF_PM_SUPPORT_TOP_PD && SOC_FAMILY_ESPRESSIF_PAU_SUPPORTED
	depends on !(SOC_ESP32P4_REV_3_0 && SOC_FAMILY_ESPRESSIF_SPIRAM)
	select SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP if !SOC_ESP32P4_REV_1_3
	default y
	help
	  Allow the main digital (TOP) peripheral power domain to switch off
	  in light sleep. The PAU and REGDMA hardware save and restore
	  selected peripheral register context over sleep so that, when a
	  driver implements sleep retention, the peripheral can resume without
	  a full re-init.

	  This option lowers light-sleep current substantially. It also adds
	  retention metadata and runtime cost. Heap is used at sleep entry,
	  so ensure enough free heap or peripheral power down during sleep
	  may not complete.

	  Whether TOP actually switches off during a given sleep still depends on
	  HAL sleep settings and each driver's policy. The domain may stay on
	  if something in the system requires it.

	  Note: UART and similar peripherals may run pre-sleep flush logic that can
	  lengthen the path to sleep. If tickless idle misbehaves after wake,
	  consider increasing the minimum idle time before sleep.

config SOC_FAMILY_ESPRESSIF_PM_SLEEP_POWER_DOWN_CPU
	bool
	default y if SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP

config SOC_FAMILY_ESPRESSIF_PM_SLP_DEFAULT_PARAMS_OPT
	bool

config SOC_FAMILY_ESPRESSIF_PM_WAKEUP_MARGIN_US
	int "Light sleep RTC wake pad (us)"
	range 0 2000
	default 1000 if SOC_SERIES_ESP32C5 && \
			SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP && \
			SOC_FAMILY_ESPRESSIF_PM_SLP_IRAM_OPT
	default 2000 if SOC_SERIES_ESP32C5 && SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP
	default 0 if SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP
	default 300
	help
	  Extra time subtracted when programming the RTC wake timer for light
	  sleep, in addition to the measured time since idle entry.
	  HAL's sleep code has an estimation to compensate for exit latency depending
	  on the hardware resources enabled. However, this compensation does not cover
	  all code involved in the sleep path. If no extra margin is added, we
	  fail to meet the kernel's wake deadline in some configurations.

	  Zephyr's exit-latency-us (DTS setting) can't be used for this compensation,
	  as the wakeup signal comes from an LP timer, not from the system timer
	  Zephyr schedules on. This means that we need to recalculate the wake
	  deadline and add an extra margin.

	  Defaults to 0 when peripheral power down is enabled (except on
	  ESP32-C5): the HAL already overestimates that wake path, so an
	  extra pad would only waste sleep.

	  ESP32-C5 needs a much larger lead when the CPU powers down: its cache
	  tags live in the CPU power domain, so every wake starts with a cold
	  cache and refills from flash, which dominates the resume path.
	  Disabling CPU power down removes the extra latency, and the IRAM
	  optimization shortens it by keeping the early wake path independent
	  of the flash cache.

config SOC_FAMILY_ESPRESSIF_TIMER_IN_IRAM
	bool

config SOC_FAMILY_ESPRESSIF_PM_SLP_IRAM_OPT
	bool "Put light sleep path code in internal RAM"
	select SOC_FAMILY_ESPRESSIF_TIMER_IN_IRAM
	help
	  Places part of the light sleep sequence in IRAM so it can run while the
	  cache is suspended. Enable when using SPI flash deep power-down or
	  flash supply power-down in light sleep (options below). Uses roughly
	  2 KB of IRAM.

config SOC_FAMILY_ESPRESSIF_SLEEP_POWER_DOWN_FLASH
	bool "Power down flash supply in light sleep (VDDSDIO path)"
	depends on !SOC_FAMILY_ESPRESSIF_PM_FLASH_KEEP_POWER_IN_LSLP
	depends on !SOC_FAMILY_ESPRESSIF_SPIRAM
	select SOC_FAMILY_ESPRESSIF_PM_SLP_IRAM_OPT
	help
	  Power down the flash supply during light sleep when the hardware allows
	  (VDDSDIO / flash domain). Higher wake latency and stricter constraints
	  than SPI command deep power-down. Do not enable with SPIRAM unless the
	  PSRAM supply is independent (not modeled in Zephyr Kconfig yet).

	  See Espressif sleep documentation for risks and board requirements.

config SOC_FAMILY_ESPRESSIF_SLEEP_SET_FLASH_DPD
	bool "SPI flash deep power-down mode in light sleep"
	depends on !SOC_FAMILY_ESPRESSIF_SLEEP_POWER_DOWN_FLASH
	select SOC_FAMILY_ESPRESSIF_PM_SLP_IRAM_OPT
	help
	  Puts the main SPI flash into deep power-down (typically command B9h)
	  during light sleep when sleep duration is long enough. Saves roughly
	  10 uA vs standby on many parts. Requires a compatible flash (exit
	  typically ABh). Tune enter/exit delays from the datasheet.

	  When enabled, the SoC linker script also places clk_utils in IRAM so
	  MSPI/CPU clock sync after light sleep can run as soon as the cache is
	  resumed, before HAL releases the flash from deep power-down.

	  Mutually exclusive with "Power down flash supply" above.

config SOC_FAMILY_ESPRESSIF_SLEEP_SPI_FLASH_ENTER_DPD_MODE_DELAY
	int "SPI flash enter deep power-down delay (us)"
	depends on SOC_FAMILY_ESPRESSIF_SLEEP_SET_FLASH_DPD
	default 25
	range 0 100
	help
	  Time CS must stay high after the enter-DPD command (tDP in datasheets).

config SOC_FAMILY_ESPRESSIF_SLEEP_SPI_FLASH_EXIT_DPD_MODE_DELAY
	int "SPI flash exit deep power-down delay (us)"
	depends on SOC_FAMILY_ESPRESSIF_SLEEP_SET_FLASH_DPD
	default 40
	range 0 100
	help
	  Time CS must stay high after the exit-DPD command (tRES1 in datasheets).

config SOC_FAMILY_ESPRESSIF_SLEEP_DEBUG
	bool

config SOC_FAMILY_ESPRESSIF_PM_SLEEP_STATS
	bool "Log light sleep statistics"
	depends on LOG
	select SOC_FAMILY_ESPRESSIF_SLEEP_DEBUG
	help
	  Log one line per light sleep window with requested and executed time,
	  fragment count, power down flags and error code. Useful to check on
	  target, without an ammeter, whether peripheral power down happened.
	  Adds a small overhead to the sleep path. The line is LOG_DBG on
	  soc_pm, so CONFIG_SOC_LOG_LEVEL_DBG is required for it to print.

endmenu # Espressif PM Config

config HEAP_MEM_POOL_ADD_SIZE_ESP32_PM
	int
	default 16384 if SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP

endif # SOC_FAMILY_ESPRESSIF
