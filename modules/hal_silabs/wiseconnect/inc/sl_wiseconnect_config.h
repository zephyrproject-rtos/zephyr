/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * WiseConnect configuration for Zephyr. It is pre-included when compiling the
 * WiseConnect library. Zephyr sources that include WiseConnect headers must
 * include it explicitly, before the first WiseConnect header, so both sides see
 * the same configuration.
 *
 * Keep these values in sync with
 * components/device/silabs/si91x/mcu/core/chip/component/siwg917*.slcc
 */

#ifndef SL_WISECONNECT_CONFIG_H
#define SL_WISECONNECT_CONFIG_H

#include <zephyr/devicetree.h>

/* Device and feature settings. */

/* RAM memory configuration, deduced from the size of the SRAM node. */
#define WC_SRAM_SIZE_KB (DT_REG_SIZE(DT_NODELABEL(sram0)) / 1024)
#if WC_SRAM_SIZE_KB == 195
#define SL_SI91X_SI917_RAM_MEM_CONFIG 1
#elif WC_SRAM_SIZE_KB == 255
#define SL_SI91X_SI917_RAM_MEM_CONFIG 2
#elif WC_SRAM_SIZE_KB == 319
#define SL_SI91X_SI917_RAM_MEM_CONFIG 3
#else
#error "Unsupported RAM size config"
#endif
#undef WC_SRAM_SIZE_KB

#define SLI_SI91X_MCU_COMMON_FLASH_MODE                1
#define SLI_SI91X_MCU_CONFIG_RADIO_BOARD_VER2          1
#define SLI_SI91X_MCU_CONFIG_RADIO_BOARD_BASE_VER      1
#define SLI_SI91X_MCU_INTERFACE                        1
#define SLI_SI91X_ENABLE_OS                            1
#define SLI_SI917                                      1
#define SLI_SI917B0                                    1
#define SLI_POWER_MANAGER_USE_CRITICAL_IRQ_FOR_PS_API  1
#define SL_SI91X_ENABLE_LITTLE_ENDIAN                  1
#define SLI_CODE_CLASSIFICATION_DISABLE                1
#define SL_SI91X_REQUIRES_INTF_PLL                     1
#define SLI_SI91X_MCU_ENABLE_FLASH_BASED_EXECUTION     1
#define SLI_SI91X_MCU_ENABLE_IPMU_APIS                 1

/* Features selected by the Zephyr configuration. */

#ifdef CONFIG_BT_SILABS_SIWX91X
#define SLI_SI91X_ENABLE_BLE 1
#endif

/* ULPSS_CLOCK_ROMDRIVER_PRESENT: replace rsi_ulpss_clk.c */
/* CLOCK_ROMDRIVER_PRESENT: replace rsi_pll.c */
#if defined(CONFIG_CLOCK_CONTROL_SILABS_SIWX91X) || defined(CONFIG_PM)
#define ULPSS_CLOCK_ROMDRIVER_PRESENT 1
#define CLOCK_ROMDRIVER_PRESENT       1
#endif

/* Replace rsi_udma.c and rsi_udma_wrapper.c */
#ifdef CONFIG_DMA_SILABS_SIWX91X_UDMA
#define UDMA_ROMDRIVER_PRESENT 1
#endif

/* Replace rsi_gpdma.c */
#ifdef CONFIG_DMA_SILABS_SIWX91X_GPDMA
#define GPDMA_ROMDRIVER_PRESENT 1
#endif

/* Replace rsi_rng.c */
#ifdef CONFIG_ENTROPY_SILABS_SIWX91X
#define RNG_ROMDRIVER_PRESENT 1
#endif

/* Replace rsi_qspi.c; PSRAM unified API when SiWx917 QSPI memc is enabled. */
#ifdef CONFIG_MEMC_SILABS_SIWX91X_QSPI
#define QSPI_ROMDRIVER_PRESENT               1
#define SLI_SI91X_MCU_PSRAM_PRESENT            1
#define SLI_SI91X_MCU_ENABLE_PSRAM_FEATURE     1

#if DT_NODE_HAS_STATUS(DT_NODELABEL(psram), okay)
#if DT_PROP(DT_NODELABEL(psram), silabs_half_sleep_supported)
#define PSRAM_HALF_SLEEP_SUPPORTED             1
#endif
#if DT_PROP(DT_NODELABEL(psram), silabs_external_ldo)
#define SLI_SI91X_MCU_EXTERNAL_LDO_FOR_PSRAM   1
#else
#define SLI_SI91X_MCU_INTERNAL_LDO_FOR_PSRAM   1
#endif
#endif /* DT_NODELABEL(psram) */
#endif /* CONFIG_MEMC_SILABS_SIWX91X_QSPI */

#ifdef CONFIG_WIFI_SILABS_SIWX91X
#define SLI_SI91X_CONFIG_WIFI6_PARAMS 1
#define SLI_SI91X_ENABLE_TWT_FEATURE  1
#ifdef CONFIG_NET_IPV6
#define SLI_SI91X_ENABLE_IPV6 1
#endif
#ifdef CONFIG_WIFI_SILABS_SIWX91X_NET_STACK_OFFLOAD
#define SLI_SI91X_OFFLOAD_NETWORK_STACK 1
#define SLI_SI91X_SOCKETS               1
#endif
#endif /* CONFIG_WIFI_SILABS_SIWX91X */

/* Despite the name, required for everything */
#ifdef CONFIG_SILABS_SIWX91X_NWP
#define SL_WIFI_COMPONENT_INCLUDED 1
#endif

#ifdef CONFIG_SILABS_SISDK_SLEEPTIMER
#define SL_CATALOG_SLEEPTIMER_PRESENT 1
#endif

#ifdef CONFIG_PM
#define SL_SI91X_TICKLESS_MODE          1
#define SL_SLEEP_TIMER                  1
#define SLI_WIRELESS_COMPONENT_PRESENT  1
#endif

#endif /* SL_WISECONNECT_CONFIG_H */
