/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <mbedtls/threading.h>
#include <psa/crypto.h>

#define WORKER_COUNT 2U
#define WORKER_TIMEOUT K_SECONDS(5)

static K_THREAD_STACK_ARRAY_DEFINE(worker_stacks, WORKER_COUNT, CONFIG_ZTEST_STACK_SIZE);
static struct k_thread worker_threads[WORKER_COUNT];
static size_t started_workers;

struct key_worker {
	struct k_sem imported;
	struct k_sem export;
};

static void export_key(void *arg, void *id, void *unused)
{
	struct key_worker *worker = arg;
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id = PSA_KEY_ID_NULL;
	uint8_t key[16];
	uint8_t exported[sizeof(key)];
	size_t exported_len;

	ARG_UNUSED(unused);

	memset(key, (uint8_t)POINTER_TO_UINT(id), sizeof(key));
	psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_EXPORT);
	zassert_equal(psa_import_key(&attributes, key, sizeof(key), &key_id), PSA_SUCCESS);
	k_sem_give(&worker->imported);
	zassert_ok(k_sem_take(&worker->export, WORKER_TIMEOUT));

	zassert_equal(psa_export_key(key_id, exported, sizeof(exported), &exported_len),
		      PSA_SUCCESS);
	zassert_equal(exported_len, sizeof(key));
	zassert_mem_equal(exported, key, sizeof(key));
	zassert_equal(psa_destroy_key(key_id), PSA_SUCCESS);
}

ZTEST(psa_threading, test_live_volatile_keys)
{
#if defined(MBEDTLS_THREADING_ALT)
	const bool concurrent = true;
#else
	const bool concurrent = false;
#endif
	static struct key_worker workers[WORKER_COUNT];

	/* Keep both keys live before export. Serialize API calls if threading is unavailable. */
	for (size_t i = 0; i < WORKER_COUNT; i++) {
		zassert_ok(k_sem_init(&workers[i].imported, 0U, 1U));
		zassert_ok(k_sem_init(&workers[i].export, 0U, 1U));
		k_thread_create(&worker_threads[i], worker_stacks[i],
				K_THREAD_STACK_SIZEOF(worker_stacks[i]), export_key, &workers[i],
				UINT_TO_POINTER(i + 1U), NULL, K_PRIO_PREEMPT(0), 0U, K_NO_WAIT);
		started_workers++;
		if (!concurrent) {
			zassert_ok(k_sem_take(&workers[i].imported, WORKER_TIMEOUT));
		}
	}

	if (concurrent) {
		for (size_t i = 0; i < WORKER_COUNT; i++) {
			zassert_ok(k_sem_take(&workers[i].imported, WORKER_TIMEOUT));
		}
	}

	for (size_t i = 0; i < WORKER_COUNT; i++) {
		k_sem_give(&workers[i].export);
		if (!concurrent) {
			zassert_ok(k_thread_join(&worker_threads[i], WORKER_TIMEOUT));
		}
	}

	if (concurrent) {
		for (size_t i = 0; i < WORKER_COUNT; i++) {
			zassert_ok(k_thread_join(&worker_threads[i], WORKER_TIMEOUT));
		}
	}
}

#if defined(MBEDTLS_THREADING_ALT)
struct condition_wait {
	mbedtls_threading_mutex_t mutex;
	mbedtls_threading_condition_variable_t condition;
	struct k_sem waiting;
	bool released;
};

static void wait_for_broadcast(void *arg, void *unused1, void *unused2)
{
	struct condition_wait *state = arg;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	zassert_ok(mbedtls_mutex_lock(&state->mutex));
	k_sem_give(&state->waiting);
	while (!state->released) {
		zassert_ok(mbedtls_condition_variable_wait(&state->condition, &state->mutex));
	}
	zassert_ok(mbedtls_mutex_unlock(&state->mutex));
}
#endif

ZTEST(psa_threading, test_condition_broadcast)
{
#if defined(MBEDTLS_THREADING_ALT)
	static struct condition_wait state;

	state.released = false;
	zassert_ok(k_sem_init(&state.waiting, 0U, WORKER_COUNT));
	mbedtls_mutex_init(&state.mutex);
	zassert_ok(mbedtls_condition_variable_init(&state.condition));

	for (size_t i = 0; i < WORKER_COUNT; i++) {
		k_thread_create(&worker_threads[i], worker_stacks[i],
				K_THREAD_STACK_SIZEOF(worker_stacks[i]), wait_for_broadcast, &state,
				NULL, NULL, K_PRIO_PREEMPT(0), 0U, K_NO_WAIT);
		started_workers++;
	}
	for (size_t i = 0; i < WORKER_COUNT; i++) {
		zassert_ok(k_sem_take(&state.waiting, WORKER_TIMEOUT));
	}

	/* Each worker holds the mutex until its condition wait begins. */
	zassert_ok(mbedtls_mutex_lock(&state.mutex));
	state.released = true;
	zassert_ok(mbedtls_condition_variable_broadcast(&state.condition));
	zassert_ok(mbedtls_mutex_unlock(&state.mutex));

	for (size_t i = 0; i < WORKER_COUNT; i++) {
		zassert_ok(k_thread_join(&worker_threads[i], WORKER_TIMEOUT));
	}
	mbedtls_condition_variable_free(&state.condition);
	mbedtls_mutex_free(&state.mutex);
#else
	ztest_test_skip();
#endif
}

static void stop_workers(void *fixture)
{
	ARG_UNUSED(fixture);

	for (size_t i = 0; i < started_workers; i++) {
		k_thread_abort(&worker_threads[i]);
	}
	started_workers = 0U;
}

ZTEST_SUITE(psa_threading, NULL, NULL, NULL, stop_workers, NULL);
