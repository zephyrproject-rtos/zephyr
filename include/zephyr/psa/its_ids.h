/*
 * Copyright (c) 2025 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_PSA_ITS_IDS_H_
#define ZEPHYR_INCLUDE_PSA_ITS_IDS_H_

/**
 * @file zephyr/psa/its_ids.h
 *
 * @brief This file defines the UID ranges of the existing users of the PSA ITS API.
 *
 * @see @ref zephyr/psa/key_ids.h
 */

/** UID range to be used by the TF-M PSA ITS Settings backend. */
#define ZEPHYR_PSA_SETTINGS_TFM_ITS_UID_RANGE_BEGIN 0x28000000
#define ZEPHYR_PSA_SETTINGS_TFM_ITS_UID_RANGE_SIZE  0x10000 /**< 64 Ki */

/** UID range to be used by the LLEXT authentication Security Floor slots. */
#define ZEPHYR_PSA_LLEXT_AUTH_ITS_UID_RANGE_BEGIN 0x28010000
#define ZEPHYR_PSA_LLEXT_AUTH_ITS_UID_RANGE_SIZE  0x100 /**< 256 */

#endif /* ZEPHYR_INCLUDE_PSA_ITS_IDS_H_ */
