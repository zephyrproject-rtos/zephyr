/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Public API for staging NXP SB (secure-binary) containers for
 *        execution by the SoC boot loader.
 *
 * An opaque NXP SB container is staged in a dedicated flash partition, then the
 * boot loader is told that an update is pending. The application never parses
 * or executes the container's commands: the boot ROM does.
 *
 * The container format (SB3.1) and the interface to the boot loader (a
 * per-SoC backend) are not visible through this API.
 *
 * @defgroup nxp_sb NXP SB container staging
 * @ingroup os_services
 * @{
 */

#ifndef ZEPHYR_INCLUDE_DFU_NXP_SB_H_
#define ZEPHYR_INCLUDE_DFU_NXP_SB_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Outcome of the last update, as reported by the boot loader. */
enum nxp_sb_result {
	/** No update result recorded: nothing was run during this boot. */
	NXP_SB_RESULT_NONE = 0,
	/** The boot loader ran the container and reported success. */
	NXP_SB_RESULT_SUCCESS,
	/** The boot loader rejected the container, or could not record its result. */
	NXP_SB_RESULT_FAILURE,
	/** The boot loader recorded something the backend cannot interpret. */
	NXP_SB_RESULT_UNKNOWN,
};

/** @brief Session state. */
enum nxp_sb_state {
	/** No container staged. */
	NXP_SB_STATE_IDLE = 0,
	/** A container is being written to the staging area. */
	NXP_SB_STATE_UPLOADING,
	/** The container is complete and the boot loader has been asked to run it. */
	NXP_SB_STATE_COMMITTED,
	/** An error occurred; the session must be erased before reuse. */
	NXP_SB_STATE_ERROR,
};

/** @brief Staging area and session status. */
struct nxp_sb_status {
	/** Size of the staging partition, in bytes. */
	uint32_t capacity;
	/** Bytes of container data accepted so far. */
	uint32_t accepted;
	/** Total container size announced by the client (0 until announced). */
	uint32_t expected;
	/** Flash write alignment of the staging area, in bytes. */
	uint16_t write_block;
	/** Staging area erase granularity, in bytes. */
	uint32_t erase_block;
	/** Session state. */
	enum nxp_sb_state state;
	/** True once the leading container header has been validated. Nothing is
	 *  written to the staging area before that happens.
	 */
	bool header_ok;
	/** Name of the container format. */
	const char *fmt;
	/** Name of the boot loader backend. */
	const char *boot;
};

/**
 * @brief Query staging capacity and session state.
 *
 * @param[out] out Status structure to fill.
 * @return 0 on success, negative errno otherwise.
 */
int nxp_sb_get_status(struct nxp_sb_status *out);

/**
 * @brief Erase the staging area, drop any update request and reset the session.
 *
 * The request is dropped as well because it points at the staging area. This
 * is also how an upload is abandoned.
 *
 * @param len Bytes to erase from the start of the staging area, rounded up to
 *            the erase granularity. 0 erases the whole area.
 * @return 0 on success, negative errno otherwise.
 */
int nxp_sb_erase(size_t len);

/**
 * @brief Append container data to the staging area.
 *
 * Writes are strictly sequential: @p off must equal the number of bytes
 * accepted so far. The first chunk (@p off == 0) starts a new session and must
 * announce the total container size in @p expected.
 *
 * The leading bytes of the container (the header) are accumulated in RAM and
 * validated as soon as they are complete. Nothing is written to the staging
 * area before that validation succeeds, so a file that is not a container is
 * refused after a few dozen bytes.
 *
 * @param off      Offset of @p data within the container.
 * @param data     Data to append.
 * @param len      Length of @p data in bytes.
 * @param expected Total container size, or 0 when already announced.
 * @return 0 on success, -EBADMSG when the header was rejected (the session
 *         turns to @ref NXP_SB_STATE_ERROR and must be erased), -EINVAL on an
 *         out-of-order or oversized request, negative errno on flash failure.
 */
int nxp_sb_write(uint32_t off, const void *data, size_t len, uint32_t expected);

/**
 * @brief Commit the staged container to the boot loader.
 *
 * Checks that the whole announced container was received and that the staged
 * header is still the one that was validated, then asks the boot loader to run
 * the container on the next reset.
 *
 * This function does not reset the device, and neither does the MCUmgr group
 * that wraps it: only the application knows what it still has to finish before
 * the reset that runs the update. Resetting is the application's job, with
 * sys_reboot(), the shell's "kernel reboot cold", or an MCUmgr os reset.
 *
 * @return 0 on success, -EALREADY when already committed, -EPERM when there is
 *         no upload to commit, -EINVAL when fewer bytes were staged than
 *         announced (the session stays in @ref NXP_SB_STATE_UPLOADING and the
 *         upload can continue), -EBADMSG when the header never passed
 *         validation, -EIO on a staging read-back mismatch, negative errno
 *         from the boot loader backend otherwise.
 */
int nxp_sb_commit(void);

/**
 * @brief Withdraw the update request and forget the last result.
 *
 * The staged container stays in flash. A committed session goes back to
 * @ref NXP_SB_STATE_UPLOADING and can be committed again.
 *
 * @return 0 on success, negative errno otherwise.
 */
int nxp_sb_cancel(void);

/**
 * @brief Read the update result left by the boot loader.
 *
 * A boot loader keeps its outcome in the same non-volatile area that carries
 * the update request, and that area is cleared before the next update can be
 * requested. How long an outcome stays readable is up to the boot loader
 * backend. An update is attempted once; a failed one needs a new upload.
 *
 * @param[out] result Meaning of what the boot loader backend reports.
 * @return 0 on success, negative errno otherwise.
 */
int nxp_sb_get_result(enum nxp_sb_result *result);

/**
 * @brief Printable name for an update result.
 *
 * @param result Update result.
 * @return NUL-terminated string.
 */
const char *nxp_sb_result_name(enum nxp_sb_result result);

/**
 * @brief Printable name for a session state.
 *
 * @param state Session state.
 * @return NUL-terminated string.
 */
const char *nxp_sb_state_name(enum nxp_sb_state state);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DFU_NXP_SB_H_ */
