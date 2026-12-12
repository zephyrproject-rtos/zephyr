/*
 * SPDX-FileCopyrightText: Copyright 2026 Ezurio
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SMARC connector Ethernet LED signal indices.
 * @ingroup smarc_gbe_signals
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_GPIO_SMARC_GBE_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_GPIO_SMARC_GBE_H_

/**
 * @defgroup smarc_gbe_signals SMARC connector Ethernet LED signals
 * @brief GPIO nexus indices for SMARC 2.x Ethernet link LED signals.
 * @ingroup devicetree-gpio-pin-headers
 * @{
 */

#define SMARC_GBE0_LINK100 0 /**< GBE0_LINK100 signal index. */
#define SMARC_GBE1_LINK100 1 /**< GBE1_LINK100 signal index. */

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_GPIO_SMARC_GBE_H_ */
