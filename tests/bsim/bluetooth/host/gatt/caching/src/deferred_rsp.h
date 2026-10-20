/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_BSIM_BLUETOOTH_HOST_GATT_CACHING_SRC_DEFERRED_RSP_H_
#define ZEPHYR_TESTS_BSIM_BLUETOOTH_HOST_GATT_CACHING_SRC_DEFERRED_RSP_H_

/* Longer than what a response can carry with the default ATT MTU */
#define VALUE_SIZE 40U

/* Values of the second deferred and of the non-deferred characteristic,
 * short enough that a Read Multiple Response holds more than one of them
 */
#define VALUE2_SIZE     12U
#define SYNC_VALUE_SIZE 4U

/* Longer than any response can carry, so that reading this non-deferred
 * characteristic fills one on its own
 */
#define FILL_VALUE_SIZE 80U

#define BLOB_OFFSET 30U
#define WRITE_SIZE  4U

/* The value the client writes, which the write method has to get as sent */
#define WRITE_DATA {0xaaU, 0xbbU, 0xccU, 0xddU}

/* STAGE_PREP_REORDER prepares the same handle twice, the first fragment at
 * offset 0 and the second right after it, each with its own byte pattern so
 * the reassembled value shows whether the two kept their arrival order.
 */
#define REORDER_FIRST_BYTE  0x10U
#define REORDER_SECOND_BYTE 0x20U

/* The error the deferred callback responds with in STAGE_ERROR,
 * STAGE_MULT_ERROR, STAGE_EXEC_ERR and the stages that reject a write
 */
#define TEST_DEFERRED_ERR 0x81

enum test_stage {
	STAGE_MULT_SYNC,
	STAGE_READ,
	STAGE_BLOB,
	STAGE_TYPE,
	STAGE_ERROR,
	STAGE_WRITE,
	STAGE_PREPARE,
	STAGE_CMD,
	STAGE_NO_METHOD,
	STAGE_MULT,
	STAGE_MULT_VL,
	STAGE_MULT_ERROR,
	STAGE_MULT_PERM,
	STAGE_MULT_FULL,
	STAGE_MULT_TUPLE,
	STAGE_MULT_INLINE_ERR,
	STAGE_NOW_ERR,
	STAGE_EXEC,
	STAGE_EXEC_ERR,
	STAGE_EXEC_EMPTY,
	STAGE_EXEC_MIXED,
	STAGE_EXEC_MIXED_ERR,
	STAGE_WRITE_ERR,
	STAGE_WRITE_NOW_ERR,
	STAGE_PREP_ERR,
	STAGE_PREP_NOW_ERR,
	STAGE_EXEC_NOPREP,
	STAGE_UNREGISTER,
	/* Only reached when an enhanced bearer is open */
	STAGE_BEARERS,
	STAGE_PREP_EXEC,
	STAGE_PREP_REORDER,
	STAGE_PREP_MIXED,
	STAGE_PREP_POOL,
	STAGE_PIPELINE_EATT,
	STAGE_PIPELINE,
	/* Only used by the prepare-count-0 image, on its own enhanced bearer */
	STAGE_PREP0,
	/* Only used by the prepare-limit image */
	STAGE_PREP_LIMIT,
};

/* Requests deferred at the same time in STAGE_BEARERS, one per bearer */
#define BEARER_SLOTS 2U

/* Prepared values deferred at the same time in STAGE_PREP_REORDER, one per
 * bearer, both for the same handle at adjacent offsets
 */
#define PREP_SLOTS 2U

/* CONFIG_BT_ATT_PREPARE_COUNT_PER_CONN of the prepare-limit image, below its
 * prepare pool
 */
#define TEST_PREP_LIMIT 2U

#define TEST_DEFERRED_SERVICE_UUID                                                                 \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x00, 0x00)

#define TEST_DEFERRED_CHRC_UUID                                                                    \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x01, 0x00)

#define TEST_CP_CHRC_UUID                                                                          \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x02, 0x00)

#define TEST_DEFERRED2_CHRC_UUID                                                                   \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x03, 0x00)

#define TEST_SYNC_CHRC_UUID                                                                        \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x04, 0x00)

#define TEST_FILL_CHRC_UUID                                                                        \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x05, 0x00)

/* Non-deferred value that still takes a prepared write, to put a non-deferred
 * value in the same Execute Write queue as a deferred one (STAGE_EXEC_MIXED).
 */
#define TEST_SYNCPREP_CHRC_UUID                                                                    \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x06, 0x00)

/* Deferred value without BT_GATT_PERM_PREPARE_WRITE: the host queues its
 * prepared values itself without asking its authorize_prepare method, and the
 * write method first sees them at Execute time (STAGE_EXEC_NOPREP).
 */
#define TEST_DEFERRED3_CHRC_UUID                                                                   \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x07, 0x00)

/* Deferred value with only a Write Command method: it takes Write Commands,
 * and Write and Prepare Write Requests are rejected (STAGE_NO_METHOD).
 */
#define TEST_CMD_ONLY_CHRC_UUID                                                                    \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x08, 0x00)

/* Deferred value with BT_GATT_PERM_PREPARE_WRITE and no Prepare Write method:
 * its Prepare Write Requests are rejected, and only Write Requests reach its
 * write method (STAGE_NO_METHOD).
 */
#define TEST_NO_AUTHORIZE_PREPARE_CHRC_UUID                                                        \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x09, 0x00)

/* Deferred value in a service registered at run time, which another thread
 * tries to unregister while the deferred methods run (STAGE_UNREGISTER).
 */
#define TEST_UNREG_SERVICE_UUID                                                                    \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x00, 0x01)

#define TEST_UNREG_CHRC_UUID                                                                       \
	BT_UUID_DECLARE_128(0x21, 0x23, 0x45, 0x67, 0x89, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,      \
			    0x07, 0x08, 0x09, 0x0a, 0x00)

#endif /* ZEPHYR_TESTS_BSIM_BLUETOOTH_HOST_GATT_CACHING_SRC_DEFERRED_RSP_H_ */
