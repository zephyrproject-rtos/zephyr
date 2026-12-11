/*
 * Copyright (c) 2026 Heimdall Power AS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/ztest.h>

/* Test credentials and their base64 encoding. */
#define CRED_1 "First test credential"
#define CRED_1_BASE64 "Rmlyc3QgdGVzdCBjcmVkZW50aWFs"
#define CRED_2 "Second, longer test credential"
#define CRED_2_BASE64 "U2Vjb25kLCBsb25nZXIgdGVzdCBjcmVkZW50aWFs"

extern struct k_heap _system_heap;

static size_t heap_allocated_bytes(void)
{
	struct sys_memory_stats stats;

	zassert_ok(sys_heap_runtime_stats_get(&_system_heap.heap, &stats));

	return stats.allocated_bytes;
}

ZTEST(tls_credentials_shell, test_del_frees_stored_credentials)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	size_t allocated_bytes = heap_allocated_bytes();
	uint8_t cred_1[sizeof(CRED_1)];
	uint8_t cred_2[sizeof(CRED_2)];
	size_t cred_1_len;
	size_t cred_2_len;

	zassert_ok(shell_execute_cmd(sh, "cred add 1 CA DEFAULT bin " CRED_1_BASE64));

	cred_1_len = sizeof(cred_1);
	zassert_ok(tls_credential_get(1, TLS_CREDENTIAL_CA_CERTIFICATE, cred_1, &cred_1_len));
	zassert_equal(cred_1_len, strlen(CRED_1));
	zassert_mem_equal(cred_1, CRED_1, cred_1_len);

	zassert_ok(shell_execute_cmd(sh, "cred add 2 CA DEFAULT bin " CRED_2_BASE64));

	cred_2_len = sizeof(cred_2);
	zassert_ok(tls_credential_get(2, TLS_CREDENTIAL_CA_CERTIFICATE, cred_2, &cred_2_len));
	zassert_equal(cred_2_len, strlen(CRED_2));
	zassert_mem_equal(cred_2, CRED_2, cred_2_len);

	/* Verify that we have increased the amount of allocated bytes. */
	zassert_true(heap_allocated_bytes() > allocated_bytes);

	/* Remove first credential. */
	zassert_ok(shell_execute_cmd(sh, "cred del 1 CA"));
	zassert_equal(tls_credential_get(1, TLS_CREDENTIAL_CA_CERTIFICATE, cred_1, &cred_1_len),
		      -ENOENT);

	/* The other stored credential is not affected. */
	cred_2_len = sizeof(cred_2);
	zassert_ok(tls_credential_get(2, TLS_CREDENTIAL_CA_CERTIFICATE, cred_2, &cred_2_len));
	zassert_equal(cred_2_len, strlen(CRED_2));
	zassert_mem_equal(cred_2, CRED_2, cred_2_len);

	/* Remove second credential. */
	zassert_ok(shell_execute_cmd(sh, "cred del 2 CA"));

	/* Verify that allocated bytes count is back to initial count. */
	zassert_equal(heap_allocated_bytes(), allocated_bytes);
}

static void *tls_credentials_shell_setup(void)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	WAIT_FOR(shell_ready(sh), 20000, k_msleep(1));
	zassert_true(shell_ready(sh), "timed out waiting for the dummy shell backend");

	return NULL;
}

ZTEST_SUITE(tls_credentials_shell, NULL, tls_credentials_shell_setup, NULL, NULL, NULL);
