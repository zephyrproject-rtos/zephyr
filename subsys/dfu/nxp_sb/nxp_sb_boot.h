/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal interface to the boot loader of the part.
 *
 * How an application tells the boot loader "run the staged container after
 * reset" is SoC specific. The core staging code only uses the functions below,
 * and exactly one backend provides them: an in-tree file selected by Kconfig
 * (for example @c nxp_sb_boot_mcxw7x.c). The unit tests provide their own.
 *
 * Internal header: not part of the public Zephyr API.
 */

#ifndef ZEPHYR_SUBSYS_DFU_NXP_SB_BOOT_H_
#define ZEPHYR_SUBSYS_DFU_NXP_SB_BOOT_H_

#include <stdint.h>

#include <zephyr/dfu/nxp_sb.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief What the boot loader needs to know about a staged container. */
struct nxp_sb_boot_req {
	/** Address of the container in the boot loader's flash address space. */
	uint32_t addr;
	/** Container size in bytes. */
	uint32_t size;
};

/**
 * @brief Human readable backend name, for example "MCX W7x boot ROM".
 *
 * @return Name of the backend, a string with static storage duration.
 */
const char *nxp_sb_boot_get_name(void);

/**
 * @brief Store the update request so the boot loader runs the staged
 *        container on the next reset.
 *
 * Any request or result left by a previous update is discarded.
 *
 * @param req Staged container address and size.
 * @return 0 on success, negative errno otherwise.
 */
int nxp_sb_boot_commit(const struct nxp_sb_boot_req *req);

/**
 * @brief Report the outcome of the update the boot loader ran, if any.
 *
 * The backend maps whatever it stores onto @ref nxp_sb_result.
 *
 * @param[out] result Update outcome.
 * @return 0 on success, negative errno otherwise.
 */
int nxp_sb_boot_get_result(enum nxp_sb_result *result);

/**
 * @brief Erase the stored request and result, so no update is attempted on
 *        the next reset.
 *
 * @return 0 on success, negative errno otherwise.
 */
int nxp_sb_boot_cancel(void);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_DFU_NXP_SB_BOOT_H_ */
