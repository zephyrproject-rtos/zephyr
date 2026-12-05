/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal interface to the NXP SB container format.
 *
 * The core never interprets container bytes itself: it hands the leading
 * @ref NXP_SB_FMT_HDR_SIZE bytes to nxp_sb_fmt_validate() as soon as they have
 * been received, and stages nothing until that validation succeeds. SB3.1 is
 * the only format today. Supporting another one means turning these
 * definitions into a Kconfig choice, not changing the core.
 *
 * Internal header: not part of the public Zephyr API.
 */

#ifndef ZEPHYR_SUBSYS_DFU_NXP_SB_FMT_H_
#define ZEPHYR_SUBSYS_DFU_NXP_SB_FMT_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Name of the container format. */
#define NXP_SB_FMT_NAME "SB3.1"

/**
 * Number of leading container bytes the core keeps in RAM and passes to
 * nxp_sb_fmt_validate(). It must be a multiple of the staging flash write
 * block size, so the validated bytes can be written out as whole flash
 * phrases.
 */
#define NXP_SB_FMT_HDR_SIZE 64U

/**
 * @brief Validate the leading bytes of a container.
 *
 * @param hdr     The first @ref NXP_SB_FMT_HDR_SIZE bytes of the container.
 * @param hdr_len Number of valid bytes in @p hdr.
 * @param total   Total container size announced by the client.
 *
 * @return 0 when the container is acceptable, -EBADMSG when a container field
 *         is rejected, -EINVAL when the arguments are inconsistent.
 */
int nxp_sb_fmt_validate(const uint8_t *hdr, uint32_t hdr_len, uint32_t total);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_DFU_NXP_SB_FMT_H_ */
