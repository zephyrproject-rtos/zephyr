/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief MCUmgr (SMP) group for staging NXP SB (secure-binary) containers.
 * @ingroup mcumgr_nxp_sb_mgmt
 */

#ifndef ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_NXP_SB_MGMT_H_
#define ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_NXP_SB_MGMT_H_

#include <zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h>

/**
 * @brief MCUmgr NXP SB staging management API
 *
 * Commands of this group drive the @ref nxp_sb API. An SB container is uploaded
 * into the staging partition and validated, then the SoC boot loader is told to
 * run it on the next boot. No MCUboot slot or swap semantics are involved.
 *
 * The group id is @ref ZEPHYR_MGMT_GRP_NXP_SB. It is a Zephyr-specific group, so
 * only clients that know the group can use it.
 *
 * @defgroup mcumgr_nxp_sb_mgmt NXP SB Staging Management
 * @ingroup mcumgr_mgmt_api
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/** Group id this group registers itself under. */
#define NXP_SB_MGMT_GROUP_ID ZEPHYR_MGMT_GRP_NXP_SB

/** Command ids of the NXP SB staging group. */
enum nxp_sb_mgmt_id {
	/** Read staging capacity, session state and last update result. */
	NXP_SB_MGMT_ID_STATUS = 0,
	/** Append a chunk of container data. */
	NXP_SB_MGMT_ID_UPLOAD = 1,
	/** Erase the staging area and reset the session. */
	NXP_SB_MGMT_ID_ERASE = 2,
	/** Commit the staged container; the boot loader runs it on the next boot. */
	NXP_SB_MGMT_ID_COMMIT = 3,
	/** Read (and optionally clear) the boot loader update result. */
	NXP_SB_MGMT_ID_RESULT = 4,

	/** Number of commands in the group, not a command. */
	NXP_SB_MGMT_ID_COUNT
};

/** Group specific SMP error codes. */
enum nxp_sb_mgmt_err {
	/** No error. */
	NXP_SB_MGMT_ERR_NONE = 0,
	/** Flash operation on the staging area failed. */
	NXP_SB_MGMT_ERR_STAGING_FAILED = 1,
	/** Container header was rejected by the format code. */
	NXP_SB_MGMT_ERR_CONTAINER_REJECTED = 2,
	/** Command issued in an unusable session state. */
	NXP_SB_MGMT_ERR_WRONG_STATE = 3,
	/** Boot loader backend failed. */
	NXP_SB_MGMT_ERR_BACKEND_FAILED = 4,
	/** Staging status could not be read. */
	NXP_SB_MGMT_ERR_STATUS_FAILED = 5,
	/** Boot loader result could not be read. */
	NXP_SB_MGMT_ERR_RESULT_FAILED = 6,
	/** Unspecified failure. */
	NXP_SB_MGMT_ERR_UNKNOWN = 7,
};

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_NXP_SB_MGMT_H_ */
