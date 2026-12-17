/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_NET_LIB_SNMP_SRC_TEST_OBJECTS_H_
#define TESTS_NET_LIB_SNMP_SRC_TEST_OBJECTS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>

/* Everything the tests register lives under an unassigned arc that sorts
 * after every standard object, so that walks end in the test subtree;
 * test_test_objects_last checks that it does.
 *
 * The tests of a MIB module go in a file of their own, built when the module
 * is, and check its row of sysORTable with expect_capability_listed(). The
 * other suites do not name the objects of a module, so that adding one
 * leaves them as they are.
 */
#define TEST_BASE 1, 3, 6, 1, 7, 1

/* The rows of table u, and snmpTrapOID.0, have names this long */
BUILD_ASSERT(CONFIG_SNMP_OID_MAX_LEN >= 11,
	     "The tests need a CONFIG_SNMP_OID_MAX_LEN of at least 11");

/* Scalars: a INTEGER, b OCTET STRING, c writable INTEGER */
#define TEST_OID_A TEST_BASE, 1
#define TEST_OID_B TEST_BASE, 2
#define TEST_OID_C TEST_BASE, 5

/* Table t: single-arc index, columns 1 and 2 */
#define TEST_OID_T_ENTRY TEST_BASE, 3, 1
#define TEST_OID_T_COL1  TEST_OID_T_ENTRY, 1
#define TEST_OID_T_COL2  TEST_OID_T_ENTRY, 2

/* Table u: two-arc index, column 1 */
#define TEST_OID_U_ENTRY TEST_BASE, 4, 1
#define TEST_OID_U_COL1  TEST_OID_U_ENTRY, 1

/* Writable scalars after table u: d with a range check, e whose commit can fail */
#define TEST_OID_D TEST_BASE, 4, 2
#define TEST_OID_E TEST_BASE, 4, 3

/* Writable scalars in front of the test subtree, where no walk of it meets
 * them: f OBJECT IDENTIFIER, g IpAddress. Both accept every value and keep
 * none.
 */
#define TEST_OID_F 1, 3, 6, 1, 7, 0, 1
#define TEST_OID_G 1, 3, 6, 1, 7, 0, 2

/* Value of e that passes the check but fails the commit */
#define TEST_E_COMMIT_FAILS 13

/* An AGENT-CAPABILITIES statement the tests list in sysORTable */
#define TEST_CAPABILITY_OID   1, 3, 6, 1, 4, 1, 99999, 2, 1
#define TEST_CAPABILITY_DESCR "Test agent capabilities"

struct test_row {
	uint32_t idx[2];
	size_t idx_len;
	int32_t value;
};

struct test_table {
	struct snmp_table table;
	struct test_row *rows;
	size_t count;
};

extern struct test_table test_t;
extern struct test_table test_u;

/* Make the row providers claim an index of one arc more than fits. */
void test_set_row_index_oversize(bool oversize);

/* Let the row providers find this many more rows and none after them, as if
 * the rows had been removed; a negative count lifts the limit.
 */
void test_set_row_lookup_limit(int count);

/* Current values of the writable scalars, changed by SET */
int32_t test_c_value(void);
int32_t test_d_value(void);
int32_t test_e_value(void);

/* How the getters of c and e behave */
enum test_get_mode {
	TEST_GET_OK,
	/* The instance does not exist, which the setter of e reports too */
	TEST_GET_ENOENT,
	TEST_GET_EIO,
	/* Block until test_get_release(), to hold the agent inside a request */
	TEST_GET_BLOCK,
};

void test_set_get_mode(enum test_get_mode mode);

/* Number of times the getter of table u was called */
size_t test_u_get_calls(void);

/* Let the getter of c call hook, or nothing when it is NULL. The hook runs
 * inside a request and must not fail an assertion, which would end the thread
 * without the request: the agent would wait for its end for ever.
 */
void test_set_get_hook(void (*hook)(void));

/* Wait until a blocking getter has been entered; false on timeout. */
bool test_get_wait_blocked(k_timeout_t timeout);
/* Let a blocking getter return. */
void test_get_release(void);

/* Restore the writable values, the getter mode and hook and the row lookups,
 * and let a getter that a failed test left blocked return.
 */
void test_c_reset(void);

#endif /* TESTS_NET_LIB_SNMP_SRC_TEST_OBJECTS_H_ */
