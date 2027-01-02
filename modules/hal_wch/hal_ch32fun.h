/*
 * Copyright (c) 2024 Dhiru Kholia
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * NOTE: See this table for IC family reference,
 * in conjunction with Page 5 of the reference manual:
 * https://www.wch-ic.com/products/productsCenter/mcuInterface?categoryId=70
 */

#ifndef _CH32FUN_H
#define _CH32FUN_H

#ifndef asm
#define asm __asm /* -std-c17 compatibility */
#endif

#if defined(CONFIG_SOC_SERIES_QINGKE_V2A)
#define CH32V003 1
#include <ch32fun.h>
#endif /* defined(CONFIG_SOC_SERIES_QINGKE_V2A) */

#if defined(CONFIG_SOC_SERIES_QINGKE_V2C)
#define CH32V00x 1
#include <ch32fun.h>
#endif /* defined(CONFIG_SOC_SERIES_QINGKE_V2C) */

#if defined(CONFIG_SOC_SERIES_QINGKE_V3A)
#define CH32V10x 1
#include <ch32fun.h>
#endif /* defined(CONFIG_SOC_SERIES_QINGKE_V3A) */

#if defined(CONFIG_SOC_SERIES_QINGKE_V3C)
#define CH57x       1
#define MCU_PACKAGE 0
#include <ch32fun.h>
#endif /* defined(CONFIG_SOC_SERIES_QINGKE_V3C) */

#if defined(CONFIG_SOC_SERIES_QINGKE_V4A)
#define CH58x       1
#define MCU_PACKAGE 2
#include <ch32fun.h>
#endif /* defined(CONFIG_SOC_SERIES_QINGKE_V4A) */

#if defined(CONFIG_SOC_SERIES_QINGKE_V4B)
#define CH32V20x    1
#define CH32V20x_D6 1
#include <ch32fun.h>
#endif /* defined(CONFIG_SOC_SERIES_QINGKE_V4B) */

#if defined(CONFIG_SOC_SERIES_QINGKE_V4C)
#if defined(CONFIG_SOC_CH32X035)
/*
 * ch32x03xhw.h defines BIT_MASK as an SPI register bit constant that is
 * unused within the HAL and collides with Zephyr's BIT_MASK(n). Save and
 * restore Zephyr's definition around the include.
 */
#pragma push_macro("BIT_MASK")
#undef BIT_MASK
#define CH32X03x 1
#else
#define CH32V20x 1
#if defined(CONFIG_SOC_CH32V208)
#define CH32V20x_D8W 1
#endif
#endif /* defined(CONFIG_SOC_CH32X035) */
#include <ch32fun.h>
#if defined(CONFIG_SOC_CH32X035)
#pragma pop_macro("BIT_MASK")
#endif
#endif /* defined(CONFIG_SOC_SERIES_QINGKE_V4C) */

#if defined(CONFIG_SOC_SERIES_QINGKE_V4F)
#define CH32V30x 1
#if defined(CONFIG_SOC_CH32V303)
#define CH32V30x_D8 1
#elif defined(CONFIG_SOC_CH32V305) || defined(CONFIG_SOC_CH32V307) || defined(CONFIG_SOC_CH32V317)
#define CH32V30x_D8C 1
#endif
#include <ch32fun.h>
#endif /* defined(CONFIG_SOC_SERIES_QINGKE_V4F) */

#if defined(CONFIG_SOC_SERIES_CH32H41X)
#define CH32H41x 1
#include <ch32fun.h>
#endif /* defined(CONFIG_SOC_SERIES_CH32H41X) */

#endif
