/*
 * Copyright (c) 2021 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Test log links
 *
 */


#include <zephyr/tc_util.h>
#include <stdbool.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <string.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_internal.h>
#include <zephyr/logging/log_multidomain_helper.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log.h>
#include "mock_log_link.h"

LOG_MODULE_REGISTER(test);

static void process(const struct log_backend *const backend,
			union log_msg_generic *msg)
{

}

static void panic(const struct log_backend *const backend)
{

}

const struct log_backend_api log_backend_test_api = {
	.process = process,
	.panic = panic
};

LOG_BACKEND_DEFINE(backend1, log_backend_test_api, false);

LOG_BACKEND_DEFINE(backend2, log_backend_test_api, false);

static void log_setup(bool backend2_enable)
{
	uint8_t offset = 0;

	log_init();
	(void)z_log_links_activate(0xFFFFFFFF, &offset);

	log_backend_enable(&backend1, NULL, LOG_LEVEL_DBG);

	if (backend2_enable) {
		log_backend_enable(&backend2, NULL, LOG_LEVEL_INF);
	} else {
		log_backend_disable(&backend2);
	}
}


static struct mock_log_link_source domain1_sources[] = {
	{ .source = "abc", .clevel = 4, .rlevel = 4},
	{ .source = "xxx", .clevel = 3, .rlevel = 3},
	{ .source = "yyy", .clevel = 2, .rlevel = 2},
	{ .source = "zzz", .clevel = 4, .rlevel = 1},
};

static struct mock_log_link_source domain2_sources[] = {
	{ .source = "abc2", .clevel = 2, .rlevel = 1},
	{ .source = "xxx2", .clevel = 2, .rlevel = 2},
	{ .source = "yyy2", .clevel = 3, .rlevel = 3},
	{ .source = "zzz2", .clevel = 4, .rlevel = 4},
};

static struct mock_log_link_source domain3_sources[] = {
	{ .source = "abc", .clevel = 4, .rlevel = 4},
	{ .source = "xxx", .clevel = 3, .rlevel = 3},
	{ .source = "yyy", .clevel = 2, .rlevel = 2},
	{ .source = "zzz", .clevel = 2, .rlevel = 1},
};

static struct mock_log_link_domain domain1 = {
	.source_cnt = ARRAY_SIZE(domain1_sources),
	.sources = domain1_sources,
	.name = "domain1"
};

static struct mock_log_link_domain domain2 = {
	.source_cnt = ARRAY_SIZE(domain2_sources),
	.sources = domain2_sources,
	.name = "domain2"
};

static struct mock_log_link_domain domain3 = {
	.source_cnt = ARRAY_SIZE(domain3_sources),
	.sources = domain3_sources,
	.name = "domain3"
};

static struct mock_log_link_domain *domains_a[] = {&domain1, &domain2};
static struct mock_log_link mock_link_a = {
	.domain_cnt = ARRAY_SIZE(domains_a),
	.domains = domains_a
};

static struct mock_log_link_domain *domains_b[] = {&domain3};
static struct mock_log_link mock_link_b = {
	.domain_cnt = ARRAY_SIZE(domains_b),
	.domains = domains_b
};

extern struct log_link_api mock_log_link_api;

LOG_LINK_DEF(mock_link1, mock_log_link_api, 0, &mock_link_a);
LOG_LINK_DEF(mock_link2, mock_log_link_api, 0, &mock_link_b);

ZTEST(log_links, test_log_domain_count)
{
	uint8_t domains_cnt;
	uint8_t exp_domains_cnt;

	log_setup(false);

	exp_domains_cnt = 1 + mock_link_a.domain_cnt + mock_link_b.domain_cnt;
	domains_cnt = log_domains_count();
	zassert_equal(domains_cnt, exp_domains_cnt,
			"Unexpected number of domains (%d)", domains_cnt);
}

ZTEST(log_links, test_log_source_count)
{
	uint8_t exp_source_cnt[] = {
		log_const_source_id(TYPE_SECTION_END(log_const)),
		/*link1*/
		domains_a[0]->source_cnt,
		domains_a[1]->source_cnt,
		domains_b[0]->source_cnt,
	};

	log_setup(false);


	for (uint8_t d = 0; d < log_domains_count(); d++) {
		uint16_t source_cnt = log_src_cnt_get(d);

		zassert_equal(source_cnt, exp_source_cnt[d],
			      "Unexpected source count (%d:%d)", d, source_cnt);
	}
}

static void test_single_compile_level(uint8_t d, uint16_t s, uint32_t exp_level)
{
	uint32_t level = log_filter_get(NULL, d, s, false);

	zassert_equal(level, exp_level,
			"%d:%d Unexpected compiled level (%d vs %d)",
			d, s, level, exp_level);
}

ZTEST(log_links, test_log_compiled_level_get)
{
	log_setup(false);

	test_single_compile_level(1, 0, domains_a[0]->sources[0].clevel);
	test_single_compile_level(1, 1, domains_a[0]->sources[1].clevel);
	test_single_compile_level(1, 3, domains_a[0]->sources[3].clevel);
	test_single_compile_level(2, 2, domains_a[1]->sources[2].clevel);
	test_single_compile_level(3, 2, domains_b[0]->sources[2].clevel);
}

static void test_single_runtime_level(uint8_t d, uint16_t s, uint8_t *link_level)
{
	uint32_t level1;
	uint32_t level2;

	level1 = log_filter_get(&backend1, d, s, true);
	level2 = log_filter_get(&backend2, d, s, true);
	zassert_equal(level1, *link_level,
			"%d:%d Unexpected compiled level (%d vs %d)",
			d, s, level1, *link_level);
	zassert_equal(level2, MIN(*link_level, LOG_LEVEL_INF),
			"%d:%d Unexpected compiled level (%d vs %d)",
			d, s, level2, MIN(*link_level, LOG_LEVEL_INF));

	log_filter_set(&backend1, d, s, 1);
	log_filter_set(&backend2, d, s, 2);
	level1 = log_filter_get(&backend1, d, s, true);
	level2 = log_filter_get(&backend2, d, s, true);
	zassert_equal(level1, 1, "%d:%d Unexpected compiled level (%d vs %d)",
			d, s, level1, 1);
	zassert_equal(level2, 2, "%d:%d Unexpected compiled level (%d vs %d)",
			d, s, level2, 2);

	/* level set in link should be the max of both level set */
	zassert_equal(*link_level, 2,
			"%d:%d Unexpected compiled level (got:%d exp:%d)",
			d, s, *link_level, 2);

}

ZTEST(log_links, test_log_runtime_level_set)
{
	log_setup(true);

	test_single_runtime_level(1, 0, &domains_a[0]->sources[0].rlevel);
	test_single_runtime_level(1, 3, &domains_a[0]->sources[3].rlevel);
	test_single_runtime_level(2, 1, &domains_a[1]->sources[1].rlevel);
	test_single_runtime_level(3, 1, &domains_b[0]->sources[1].rlevel);
}

ZTEST(log_links, test_log_domain_name_get)
{
	zassert_str_equal(log_domain_name_get(0), "",
			  "Unexpected domain name");
	zassert_equal(strcmp(log_domain_name_get(1), "domain1"), 0,
			"Unexpected domain name (%s)", log_domain_name_get(1));
	zassert_equal(strcmp(log_domain_name_get(2), "domain2"), 0,
			"Unexpected domain name (%s)", log_domain_name_get(2));
	zassert_equal(strcmp(log_domain_name_get(3), "domain3"), 0,
			"Unexpected domain name (%s)", log_domain_name_get(3));
}

static void test_single_log_source_name_get(uint8_t d, uint16_t s,
						const char *exp_name)
{
	const char *name = log_source_name_get(d, s);

	if (exp_name == NULL) {
		zassert_equal(name, exp_name);
		return;
	}

	zassert_equal(strcmp(name, exp_name), 0, "%d:%d Unexpected source name",
			d, s);
}

ZTEST(log_links, test_log_source_name_get)
{
	const char *exp_name = domains_a[0]->sources[0].source;

	log_setup(false);

	test_single_log_source_name_get(1, 0, exp_name);
	test_single_log_source_name_get(1, 1, domains_a[0]->sources[1].source);
	test_single_log_source_name_get(2, 2, domains_a[1]->sources[2].source);
	test_single_log_source_name_get(3, 3, domains_b[0]->sources[3].source);

	/* Try fetching invalid sources, it should not change the cached name */
	for (uint16_t s = 0; s < CONFIG_LOG_SOURCE_NAME_CACHE_ENTRY_COUNT; s++) {
		test_single_log_source_name_get(1, s + 100, NULL);
	}

	domains_a[0]->sources[0].source = "new_name";
	/* Even though source name changed, the cached name should not change. */
	test_single_log_source_name_get(1, 0, exp_name);
}

static void mock_links_reset(void *fixture)
{
	ARG_UNUSED(fixture);

	if (z_log_in_panic_mode()) {
		log_core_init();
	}

	mock_link_a.domain_name_err = 0;
	mock_link_a.source_name_err = 0;
	mock_link_a.lookup_delay_ms = 0;
	atomic_set(&mock_link_a.lookup_calls, 0);
	mock_link_b.domain_name_err = 0;
	mock_link_b.source_name_err = 0;
	mock_link_b.lookup_delay_ms = 0;
	atomic_set(&mock_link_b.lookup_calls, 0);
}

static const struct mock_log_link_domain *expected_domain(uint8_t domain_id)
{
	switch (domain_id) {
	case 1U:
		return domains_a[0];
	case 2U:
		return domains_a[1];
	case 3U:
		return domains_b[0];
	default:
		return NULL;
	}
}

ZTEST(log_links, test_log_name_error_and_boundaries)
{
	const int attempts = CONFIG_LOG_SOURCE_NAME_CACHE_ENTRY_COUNT + 4;
	char buf[CONFIG_LOG_SOURCE_NAME_CACHE_ENTRY_SIZE];
	char tiny[4];

	log_setup(false);

	/* Repeated source lookup errors must not exhaust the cache. */
	mock_link_a.source_name_err = -EIO;
	for (int i = 0; i < attempts; i++) {
		const char *name = log_source_name_get(1U, (uint32_t)(100 + i));

		zassert_is_null(name, "Expected NULL on lookup error (iter %d)", i);
	}
	mock_link_a.source_name_err = 0;

	/* Repeated domain lookup errors on an uncached domain must fall back cleanly. */
	mock_link_b.domain_name_err = -EIO;
	for (uint8_t d = 1U; d <= 2U; d++) {
		(void)log_domain_name_get(d);
	}
	zassert_str_equal(z_log_domain_name_get_buf(3U, buf, sizeof(buf)), "invalid",
			  "Expected invalid on domain lookup error");
	mock_link_b.domain_name_err = 0;

	/* Unknown domain IDs (no link) must not crash or leak slots. */
	zassert_str_equal(z_log_domain_name_get_buf(99U, buf, sizeof(buf)), "invalid");
	zassert_is_null(z_log_source_name_get_buf(99U, 0U, buf, sizeof(buf)));

	/* Invalid caller buffer arguments. */
	zassert_str_equal(z_log_domain_name_get_buf(1U, NULL, sizeof(buf)), "invalid");
	zassert_str_equal(z_log_domain_name_get_buf(1U, buf, 0U), "invalid");
	zassert_is_null(z_log_source_name_get_buf(1U, 0U, NULL, sizeof(buf)));
	zassert_is_null(z_log_source_name_get_buf(1U, 0U, buf, 0U));

	/* Short buffer truncates and NUL-terminates cleanly. */
	zassert_str_equal(z_log_domain_name_get_buf(1U, tiny, sizeof(tiny)), "dom");
	zassert_str_equal(z_log_source_name_get_buf(2U, 0U, tiny, sizeof(tiny)), "abc");

	/* Cache must still serve uncached valid entries after all error paths. */
	zassert_str_equal(z_log_domain_name_get_buf(3U, buf, sizeof(buf)), "domain3");
	zassert_str_equal(z_log_source_name_get_buf(3U, 2U, buf, sizeof(buf)),
			  domains_b[0]->sources[2].source);
}

#define CACHE_TEST_STACK_SIZE 2048

static K_THREAD_STACK_DEFINE(worker_stack_a, CACHE_TEST_STACK_SIZE);
static K_THREAD_STACK_DEFINE(worker_stack_b, CACHE_TEST_STACK_SIZE);
static struct k_thread worker_thread_a;
static struct k_thread worker_thread_b;
static struct k_sem worker_done;
static atomic_t worker_failures;

static void concurrent_lookup_worker(void *p1, void *p2, void *p3)
{
	uint32_t offset = (uint32_t)(uintptr_t)p1;
	char dbuf[CONFIG_LOG_DOMAIN_NAME_CACHE_ENTRY_SIZE];
	char sbuf[CONFIG_LOG_SOURCE_NAME_CACHE_ENTRY_SIZE];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* 12 distinct valid (domain, source) pairs exceed the 8-entry cache and
	 * exercise concurrent misses, insertions, and LRU evictions.
	 */
	for (uint32_t round = 0U; round < 4U; round++) {
		for (uint32_t idx = 0U; idx < 12U; idx++) {
			uint32_t pair = (idx + offset + round) % 12U;
			uint8_t d = (uint8_t)(1U + (pair / 4U));
			uint32_t s = pair % 4U;
			const struct mock_log_link_domain *want = expected_domain(d);
			const char *dname = z_log_domain_name_get_buf(d, dbuf, sizeof(dbuf));
			const char *sname = z_log_source_name_get_buf(d, s, sbuf, sizeof(sbuf));

			if ((dname == NULL) || (strcmp(dname, want->name) != 0) ||
			    (sname == NULL) || (strcmp(sname, want->sources[s].source) != 0)) {
				atomic_inc(&worker_failures);
			}
		}
	}

	k_sem_give(&worker_done);
}

ZTEST(log_links, test_log_name_cache_concurrent_buf_lookups)
{
	int rc_a;
	int rc_b;

	log_setup(false);

	mock_link_a.lookup_delay_ms = 1;
	mock_link_b.lookup_delay_ms = 1;
	atomic_set(&worker_failures, 0);
	k_sem_init(&worker_done, 0, 2);

	k_thread_create(&worker_thread_a, worker_stack_a, CACHE_TEST_STACK_SIZE,
			concurrent_lookup_worker, (void *)(uintptr_t)0U, NULL, NULL,
			K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	k_thread_create(&worker_thread_b, worker_stack_b, CACHE_TEST_STACK_SIZE,
			concurrent_lookup_worker, (void *)(uintptr_t)6U, NULL, NULL,
			K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	rc_a = k_sem_take(&worker_done, K_SECONDS(10));
	rc_b = k_sem_take(&worker_done, K_SECONDS(10));
	(void)k_thread_join(&worker_thread_a, K_SECONDS(2));
	(void)k_thread_join(&worker_thread_b, K_SECONDS(2));

	zassert_ok(rc_a, "Worker A timed out");
	zassert_ok(rc_b, "Worker B timed out");
	zassert_equal(atomic_get(&worker_failures), 0, "Concurrent cache lookups saw %d mismatches",
		      (int)atomic_get(&worker_failures));
}

struct evict_capture_ctx {
	char buf[128];
	size_t len;
	bool triggered_eviction;
	int evict_wait_rc;
};

static struct k_sem evict_start;
static struct k_sem evict_done;

static void evictor_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_take(&evict_start, K_FOREVER);

	/* Fill both domain and source caches with other entries to evict (1, 0). */
	for (uint8_t d = 2U; d <= 3U; d++) {
		(void)log_domain_name_get(d);
		for (uint32_t s = 0U; s < 4U; s++) {
			(void)log_source_name_get(d, s);
		}
	}
	for (uint32_t s = 1U; s < 4U; s++) {
		(void)log_source_name_get(1U, s);
	}

	k_sem_give(&evict_done);
}

static int evict_capture_out(uint8_t *data, size_t length, void *ctx)
{
	struct evict_capture_ctx *cap = ctx;
	size_t room = sizeof(cap->buf) - 1U - cap->len;
	size_t n = MIN(length, room);

	if (!cap->triggered_eviction) {
		cap->triggered_eviction = true;
		k_sem_give(&evict_start);
		cap->evict_wait_rc = k_sem_take(&evict_done, K_SECONDS(5));
	}

	if (n > 0U) {
		memcpy(&cap->buf[cap->len], data, n);
		cap->len += n;
		cap->buf[cap->len] = '\0';
	}
	return (int)length;
}

ZTEST(log_links, test_log_output_survives_concurrent_cache_eviction)
{
	uint8_t fmt_buf[16];
	struct evict_capture_ctx cap = {0};
	struct log_output_control_block cb = {
		.ctx = &cap,
	};
	const struct log_output out = {
		.func = evict_capture_out,
		.control_block = &cb,
		.buf = fmt_buf,
		.size = sizeof(fmt_buf),
	};
	union {
		struct log_msg msg;
		uint8_t raw[sizeof(struct log_msg) + 8];
	} storage;

	log_setup(false);
	k_sem_init(&evict_start, 0, 1);
	k_sem_init(&evict_done, 0, 1);

	k_thread_create(&worker_thread_a, worker_stack_a, CACHE_TEST_STACK_SIZE, evictor_worker,
			NULL, NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	memset(&storage, 0, sizeof(storage));
	storage.msg.hdr.desc.type = Z_LOG_MSG_LOG;
	storage.msg.hdr.desc.domain = 1U;
	storage.msg.hdr.desc.level = LOG_LEVEL_INF;
	storage.msg.hdr.source = (void *)(uintptr_t)0U;

	log_output_msg_process(&out, &storage.msg,
			       LOG_OUTPUT_FLAG_TIMESTAMP | LOG_OUTPUT_FLAG_LEVEL);

	(void)k_thread_join(&worker_thread_a, K_SECONDS(2));

	zassert_true(cap.triggered_eviction, "Output callback never ran");
	zassert_ok(cap.evict_wait_rc, "Evictor worker timed out");
	zassert_not_null(strstr(cap.buf, "domain1/abc:"),
			 "Formatted line corrupted by cache eviction: %s", cap.buf);
}

ZTEST(log_links, test_log_name_cache_panic_mode_skips_remote_fetch)
{
	char buf[CONFIG_LOG_SOURCE_NAME_CACHE_ENTRY_SIZE];

	log_setup(false);

	/* Fill all 8 source cache slots with domains 1 and 2 so (3, 2) is evicted. */
	for (uint8_t d = 1U; d <= 2U; d++) {
		(void)z_log_domain_name_get_buf(d, buf, sizeof(buf));
		for (uint32_t s = 0U; s < 4U; s++) {
			(void)z_log_source_name_get_buf(d, s, buf, sizeof(buf));
		}
	}

	atomic_set(&mock_link_a.lookup_calls, 0);
	atomic_set(&mock_link_b.lookup_calls, 0);

	log_panic();
	/* Second log_panic() call must be an immediate no-op. */
	log_panic();

	/* Cached entries remain readable under spinlock in panic mode. */
	zassert_str_equal(z_log_domain_name_get_buf(1U, buf, sizeof(buf)), "domain1");
	zassert_str_equal(z_log_source_name_get_buf(1U, 0U, buf, sizeof(buf)), "abc");

	/* Uncached entries must return fallback without calling the link. */
	zassert_is_null(z_log_source_name_get_buf(3U, 2U, buf, sizeof(buf)));
	zassert_equal(atomic_get(&mock_link_a.lookup_calls), 0,
		      "Unexpected remote call on cache hit in panic mode");
	zassert_equal(atomic_get(&mock_link_b.lookup_calls), 0,
		      "Unexpected remote call on cache miss in panic mode");
}

struct fake_md_transport {
	struct log_multidomain_link remote;
	struct k_work_delayable reply_work;
	uint8_t reply_buf[32];
	size_t reply_len;
	bool drop_reply;
	bool inject_stale_first;
	int send_err;
	int reply_delay_ms;
	atomic_t in_flight;
	atomic_t max_in_flight;
};

static struct fake_md_transport fake_md;

static void fake_md_reply_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct fake_md_transport *tr = CONTAINER_OF(dwork, struct fake_md_transport, reply_work);

	atomic_dec(&tr->in_flight);
	log_multidomain_link_on_recv_cb(&tr->remote, tr->reply_buf, tr->reply_len);
}

static int fake_md_init(struct log_multidomain_link *link_remote)
{
	struct fake_md_transport *tr = CONTAINER_OF(link_remote, struct fake_md_transport, remote);

	k_work_init_delayable(&tr->reply_work, fake_md_reply_handler);
	return 0;
}

static size_t build_source_name_reply(uint8_t *buf, size_t cap, uint16_t source_id)
{
	static const char *const names[] = {"src_zero", "src_one", "src_two", "src_three"};
	const char *name = names[source_id % ARRAY_SIZE(names)];
	size_t nlen = strlen(name);
	size_t hdr_len = offsetof(struct log_multidomain_msg, data.source_name.name);
	struct log_multidomain_msg *reply = (struct log_multidomain_msg *)buf;

	zassert_true(hdr_len + nlen + 1U <= cap);
	memset(buf, 0, hdr_len + nlen + 1U);
	reply->id = Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_NAME;
	reply->status = Z_LOG_MULTIDOMAIN_STATUS_OK;
	reply->data.source_name.domain_id = 0U;
	reply->data.source_name.source_id = source_id;
	memcpy(reply->data.source_name.name, name, nlen + 1U);
	return hdr_len + nlen + 1U;
}

static int fake_md_send(struct log_multidomain_link *link_remote, void *data, size_t len)
{
	struct fake_md_transport *tr = CONTAINER_OF(link_remote, struct fake_md_transport, remote);
	const struct log_multidomain_msg *req = (const struct log_multidomain_msg *)data;
	struct log_multidomain_msg *reply = (struct log_multidomain_msg *)tr->reply_buf;
	atomic_val_t cur;
	atomic_val_t prev;

	ARG_UNUSED(len);

	if (tr->send_err != 0) {
		return tr->send_err;
	}

	if (tr->drop_reply) {
		return 0;
	}

	if ((req->id == Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_NAME) && tr->inject_stale_first) {
		uint8_t stale_buf[32];
		size_t stale_len = build_source_name_reply(stale_buf, sizeof(stale_buf),
							   req->data.source_name.source_id ^ 1U);

		log_multidomain_link_on_recv_cb(&tr->remote, stale_buf, stale_len);
	}

	cur = atomic_inc(&tr->in_flight) + 1;
	do {
		prev = atomic_get(&tr->max_in_flight);
		if (cur <= prev) {
			break;
		}
	} while (!atomic_cas(&tr->max_in_flight, prev, cur));

	switch (req->id) {
	case Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_NAME:
		tr->reply_len = build_source_name_reply(tr->reply_buf, sizeof(tr->reply_buf),
							req->data.source_name.source_id);
		break;
	case Z_LOG_MULTIDOMAIN_ID_GET_DOMAIN_CNT:
		memset(tr->reply_buf, 0, sizeof(*reply));
		reply->id = Z_LOG_MULTIDOMAIN_ID_GET_DOMAIN_CNT;
		reply->status = Z_LOG_MULTIDOMAIN_STATUS_OK;
		reply->data.domain_cnt.count = 1U;
		tr->reply_len = sizeof(*reply);
		break;
	case Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_CNT:
		memset(tr->reply_buf, 0, sizeof(*reply));
		reply->id = Z_LOG_MULTIDOMAIN_ID_GET_SOURCE_CNT;
		reply->status = Z_LOG_MULTIDOMAIN_STATUS_OK;
		reply->data.source_cnt.domain_id = req->data.source_cnt.domain_id;
		reply->data.source_cnt.count = 2U;
		tr->reply_len = sizeof(*reply);
		break;
	case Z_LOG_MULTIDOMAIN_ID_READY:
		memset(tr->reply_buf, 0, sizeof(*reply));
		reply->id = Z_LOG_MULTIDOMAIN_ID_READY;
		reply->status = Z_LOG_MULTIDOMAIN_STATUS_OK;
		tr->reply_len = sizeof(*reply);
		break;
	default:
		zassert_unreachable("Unexpected fake_md request id %u", req->id);
		break;
	}

	k_work_schedule(&tr->reply_work, K_MSEC(tr->reply_delay_ms));
	return 0;
}

static const struct log_multidomain_link_transport_api fake_md_transport_api = {
	.init = fake_md_init,
	.send = fake_md_send,
};

static struct log_link_ctrl_blk fake_md_ctrl_blk;
static const struct log_link fake_md_link = {
	.api = &log_multidomain_link_api,
	.ctx = &fake_md.remote,
	.ctrl_blk = &fake_md_ctrl_blk,
	.name = "fake_md",
};

struct md_worker_arg {
	uint16_t source_id;
	const char *expected;
};

static void md_lookup_worker(void *p1, void *p2, void *p3)
{
	const struct md_worker_arg *arg = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (int i = 0; i < 4; i++) {
		char buf[16];
		size_t len = sizeof(buf);
		int err = log_multidomain_link_api.get_source_name(&fake_md_link, 0U,
								   arg->source_id, buf, &len);

		if ((err != 0) || (strcmp(buf, arg->expected) != 0)) {
			atomic_inc(&worker_failures);
		}
	}
	k_sem_give(&worker_done);
}

ZTEST(log_links, test_multidomain_link_serializes_concurrent_lookups)
{
	struct md_worker_arg arg_a = {.source_id = 0U, .expected = "src_zero"};
	struct md_worker_arg arg_b = {.source_id = 1U, .expected = "src_one"};
	struct k_work_sync sync;
	int rc_a;
	int rc_b;

	memset(&fake_md, 0, sizeof(fake_md));
	fake_md.remote.transport_api = &fake_md_transport_api;
	fake_md.reply_delay_ms = 5;
	zassert_ok(log_multidomain_link_api.initiate(&fake_md_link, NULL));

	atomic_set(&worker_failures, 0);
	k_sem_init(&worker_done, 0, 2);

	k_thread_create(&worker_thread_a, worker_stack_a, CACHE_TEST_STACK_SIZE, md_lookup_worker,
			&arg_a, NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	k_thread_create(&worker_thread_b, worker_stack_b, CACHE_TEST_STACK_SIZE, md_lookup_worker,
			&arg_b, NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	rc_a = k_sem_take(&worker_done, K_SECONDS(10));
	rc_b = k_sem_take(&worker_done, K_SECONDS(10));
	(void)k_thread_join(&worker_thread_a, K_SECONDS(2));
	(void)k_thread_join(&worker_thread_b, K_SECONDS(2));
	(void)k_work_cancel_delayable_sync(&fake_md.reply_work, &sync);

	zassert_ok(rc_a, "Multidomain worker A timed out");
	zassert_ok(rc_b, "Multidomain worker B timed out");
	zassert_equal(atomic_get(&fake_md.max_in_flight), 1,
		      "Expected serialized per-link RPCs, saw %d concurrent",
		      (int)atomic_get(&fake_md.max_in_flight));
	zassert_equal(atomic_get(&worker_failures), 0,
		      "Concurrent multidomain link lookups saw %d failures",
		      (int)atomic_get(&worker_failures));
}

ZTEST(log_links, test_multidomain_link_ignores_late_reply_after_timeout)
{
	char canary[16];
	char buf[16];
	size_t len = sizeof(canary);
	uint8_t late_reply[32];
	size_t late_len;
	struct k_work_sync sync;
	int err;

	memset(&fake_md, 0, sizeof(fake_md));
	fake_md.remote.transport_api = &fake_md_transport_api;
	fake_md.drop_reply = true;
	zassert_ok(log_multidomain_link_api.initiate(&fake_md_link, NULL));

	memset(canary, 0x5A, sizeof(canary));
	err = log_multidomain_link_api.get_source_name(&fake_md_link, 0U, 2U, canary, &len);
	zassert_equal(err, -EAGAIN, "Expected timeout (-EAGAIN), got %d", err);

	/* Deliver a late reply after the caller already timed out. */
	late_len = build_source_name_reply(late_reply, sizeof(late_reply), 2U);
	log_multidomain_link_on_recv_cb(&fake_md.remote, late_reply, late_len);

	/* Canary buffer and length must be untouched by the late reply. */
	for (size_t i = 0; i < sizeof(canary); i++) {
		zassert_equal(canary[i], 0x5A, "Late reply corrupted timed-out buffer");
	}
	zassert_equal(len, sizeof(canary), "Late reply corrupted timed-out length");

	/* Subsequent lookup must still succeed cleanly without a stale semaphore count. */
	fake_md.drop_reply = false;
	fake_md.reply_delay_ms = 1;
	len = sizeof(buf);
	err = log_multidomain_link_api.get_source_name(&fake_md_link, 0U, 3U, buf, &len);
	(void)k_work_cancel_delayable_sync(&fake_md.reply_work, &sync);
	zassert_ok(err, "Lookup after timeout failed: %d", err);
	zassert_str_equal(buf, "src_three");
}

ZTEST(log_links, test_multidomain_link_ignores_mismatched_source_reply)
{
	char buf[16];
	size_t len = sizeof(buf);
	struct k_work_sync sync;
	int err;

	memset(&fake_md, 0, sizeof(fake_md));
	fake_md.remote.transport_api = &fake_md_transport_api;
	fake_md.inject_stale_first = true;
	fake_md.reply_delay_ms = 5;
	zassert_ok(log_multidomain_link_api.initiate(&fake_md_link, NULL));

	err = log_multidomain_link_api.get_source_name(&fake_md_link, 0U, 2U, buf, &len);
	(void)k_work_cancel_delayable_sync(&fake_md.reply_work, &sync);
	zassert_ok(err, "Lookup with mismatched stale reply failed: %d", err);
	zassert_str_equal(buf, "src_two", "Mismatched late reply poisoned lookup result: %s", buf);
}

ZTEST(log_links, test_multidomain_link_activate_retries_after_send_error)
{
	struct k_work_sync sync;
	int err;

	memset(&fake_md, 0, sizeof(fake_md));
	memset(&fake_md_ctrl_blk, 0, sizeof(fake_md_ctrl_blk));
	fake_md.remote.transport_api = &fake_md_transport_api;
	fake_md.reply_delay_ms = 1;
	zassert_ok(log_multidomain_link_api.initiate(&fake_md_link, NULL));
	log_multidomain_link_on_started(&fake_md.remote, 0);

	/* Transient send error must not poison link_remote->status for later retries. */
	fake_md.send_err = -EBUSY;
	err = log_multidomain_link_api.activate(&fake_md_link);
	zassert_equal(err, -EBUSY, "Expected -EBUSY on transient send failure, got %d", err);

	fake_md.send_err = 0;
	err = log_multidomain_link_api.activate(&fake_md_link);
	(void)k_work_cancel_delayable_sync(&fake_md.reply_work, &sync);
	zassert_ok(err, "Retry activate() failed after transient send error: %d", err);
	zassert_equal(fake_md_ctrl_blk.domain_cnt, 1U);
	zassert_equal(fake_md_ctrl_blk.source_cnt[0], 2U);
}

ZTEST_SUITE(log_links, NULL, NULL, mock_links_reset, mock_links_reset, NULL);
