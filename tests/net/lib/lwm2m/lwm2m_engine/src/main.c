/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/fff.h>
#include <zephyr/logging/log.h>
#include <zephyr/ztest.h>
#include <zephyr/net/socket.h>

#include "lwm2m_engine.h"
#include "lwm2m_rd_client.h"

#include "stubs.h"
#if defined(CONFIG_NATIVE_SIM_SLOWDOWN_TO_REAL_TIME)
#include "nsi_timer_model.h"
#endif

#define LOG_LEVEL	LOG_LEVEL_DBG
LOG_MODULE_REGISTER(lwm2m_engine_test);

DEFINE_FFF_GLOBALS;
#define FFF_FAKES_LIST(FAKE)

static uint8_t my_buf[256];
static uint16_t my_data_len = 1;
static struct lwm2m_message my_msg;
static struct lwm2m_engine_obj_field my_obj_field;

static int lwm2m_get_res_buf_custom_fake(const struct lwm2m_obj_path *path, void **buffer_ptr,
					 uint16_t *buffer_len, uint16_t *data_len,
					 uint8_t *data_flags)
{
	if (buffer_ptr) {
		*buffer_ptr = my_buf;
	}
	if (buffer_len) {
		*buffer_len = sizeof(my_buf);
	}
	if (data_len) {
		*data_len = my_data_len;
	}

	return 0;
}

static struct lwm2m_message *find_msg_custom_fake(struct coap_pending *pending,
						  struct coap_reply *reply)
{
	return &my_msg;
}

static struct lwm2m_engine_obj_field *
lwm2m_get_engine_obj_field_custom_fake(struct lwm2m_engine_obj *obj, int res_id)
{
	return &my_obj_field;
}

static int lwm2m_get_bool_custom_fake(const struct lwm2m_obj_path *path, bool *value)
{
	*value = false;

	return 0;
}

static void test_service(struct k_work *work)
{
	k_sleep(K_MSEC(10));
}

static int self_calls;
static int pair_calls;

/* A handler may schedule itself again from inside the dispatch loop */
static void self_service(struct k_work *work)
{
	self_calls++;
	if (self_calls < 3) {
		(void)lwm2m_engine_call_now(self_service);
	}
}

static void pair_service_a(struct k_work *work)
{
	pair_calls++;
}

static void pair_service_b(struct k_work *work)
{
	pair_calls++;
}

static void setup(void *data)
{
#if defined(CONFIG_NATIVE_SIM_SLOWDOWN_TO_REAL_TIME)
	/* It is enough that some slow-down is happening on sleeps, it does not have to be
	 * real time
	 */
	hwtimer_set_rt_ratio(100.0);
#endif
	/* Register resets */
	DO_FOREACH_FAKE(RESET_FAKE);

	/* reset common FFF internal structures */
	FFF_RESET_HISTORY();

	clear_socket_events();
	clear_zero_timeout_polls();
	set_poll_hook(NULL);
	lwm2m_get_res_buf_fake.custom_fake = lwm2m_get_res_buf_custom_fake;
	find_msg_fake.custom_fake = find_msg_custom_fake;
	lwm2m_get_engine_obj_field_fake.custom_fake = lwm2m_get_engine_obj_field_custom_fake;
	lwm2m_get_bool_fake.custom_fake = lwm2m_get_bool_custom_fake;
}

ZTEST_SUITE(lwm2m_engine, NULL, NULL, setup, NULL, NULL);

ZTEST(lwm2m_engine, test_start_stop)
{
	int ret;
	struct lwm2m_ctx ctx;
	char host_name[10] = "my_host";

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;
	ctx.desthostname = host_name;
	ctx.desthostnamelen = strlen(host_name);
	ctx.use_dtls = true;

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	zassert_equal(lwm2m_engine_dedup_clear_fake.call_count, 1,
		      "Request cache not cleared on socket start");

	struct lwm2m_ctx **eng_ctx = lwm2m_sock_ctx();
	int nfds = lwm2m_sock_nfds();

	zassert_not_null(eng_ctx);
	zassert_true(nfds > 0);
	zassert_equal(eng_ctx[0], &ctx);

	/* wait for socket receive thread */
	k_sleep(K_MSEC(1000));
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
}

ZTEST(lwm2m_engine, test_pause_resume)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	ret = lwm2m_engine_resume();
	zassert_equal(ret, -EPERM);
	ret = lwm2m_engine_pause();
	zassert_equal(ret, 0);
	ret = lwm2m_engine_pause();
	zassert_equal(ret, 0);
	ret = lwm2m_engine_resume();
	zassert_equal(ret, 0);
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
}

ZTEST(lwm2m_engine, test_engine_add_service)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	ctx.load_credentials = NULL;

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	ret = lwm2m_engine_add_service(test_service, 1000);
	zassert_equal(ret, 0);
	/* wait for socket receive thread */
	k_sleep(K_MSEC(1500));
	ret = lwm2m_engine_update_service_period(test_service, 500);
	zassert_equal(ret, 0);
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
}

ZTEST(lwm2m_engine, test_service_dispatch)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	ctx.load_credentials = NULL;

	self_calls = 0;
	pair_calls = 0;

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);

	/* Two services due at once, and one that reschedules itself twice */
	ret = lwm2m_engine_call_now(pair_service_a);
	zassert_equal(ret, 0);
	ret = lwm2m_engine_call_now(pair_service_b);
	zassert_equal(ret, 0);
	ret = lwm2m_engine_call_now(self_service);
	zassert_equal(ret, 0);

	k_sleep(K_MSEC(200));
	zassert_equal(pair_calls, 2);
	zassert_equal(self_calls, 3);

	/* A one-shot service is gone once it ran; a removed service is not found */
	ret = lwm2m_engine_update_service_period(pair_service_a, 0);
	zassert_equal(ret, -ENOENT);

	/* A periodic service can be rescheduled and removed from another thread.
	 * The one-shot is due far enough away that it cannot run before it is removed.
	 */
	ret = lwm2m_engine_add_service(test_service, 1000);
	zassert_equal(ret, 0);
	ret = lwm2m_engine_call_at(test_service, k_uptime_get() + 10000);
	zassert_equal(ret, 0);
	ret = lwm2m_engine_update_service_period(test_service, 0);
	zassert_equal(ret, 1);
	ret = lwm2m_engine_update_service_period(test_service, 0);
	zassert_equal(ret, -ENOENT);

	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
}

ZTEST(lwm2m_engine, test_no_sa_family)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, -EPROTONOSUPPORT);
	lwm2m_engine_stop(&ctx);
}

ZTEST(lwm2m_engine, test_connect_fail)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;
	ctx.remote_addr_storage.ss_family = NET_AF_INET;

	errno = ENETDOWN;
	z_impl_zsock_connect_fake.return_val = -1;
	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, -ENETDOWN);
	zassert_equal(lwm2m_engine_dedup_clear_fake.call_count, 0,
		      "Request cache cleared without a connected socket");
	lwm2m_engine_stop(&ctx);
}

ZTEST(lwm2m_engine, test_socket_suspend_resume_connection)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;
	ctx.remote_addr_storage.ss_family = NET_AF_INET;

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	ret = lwm2m_socket_suspend(&ctx);
	zassert_equal(ret, 0);
	zassert_equal(ctx.connection_suspended, true);
	ret = lwm2m_engine_connection_resume(&ctx);
	zassert_equal(ret, 0);
	zassert_equal(ctx.connection_suspended, false);
	lwm2m_engine_stop(&ctx);
}

ZTEST(lwm2m_engine, test_check_notifications)
{
	int ret;
	struct lwm2m_ctx ctx;
	struct observe_node obs;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	sys_slist_init(&ctx.observer);

	obs.last_timestamp = k_uptime_get();
	obs.event_timestamp = k_uptime_get() + 1000U;
	obs.resource_update = false;
	obs.active_notify = NULL;

	sys_slist_append(&ctx.observer, &obs.node);

	lwm2m_rd_client_is_registred_fake.return_val = true;
	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	/* wait for socket receive thread */
	k_sleep(K_MSEC(2000));
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
	zassert_equal(generate_notify_message_fake.call_count, 1, "Notify message not generated");
	zassert_equal(engine_observe_shedule_next_event_fake.call_count, 1,
		      "Next observe event not scheduled");
}

static int64_t schedule_next_event_custom_fake(struct observe_node *obs, uint16_t srv_obj_inst,
					       const int64_t timestamp)
{
	return timestamp + 10000;
}

/* Run the engine for 1 s with the given observations and check how many
 * times it polled with a zero timeout.
 */
static void run_observations(struct observe_node *obs, size_t count, uint32_t zero_polls)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	sys_slist_init(&ctx.observer);
	for (size_t i = 0; i < count; i++) {
		sys_slist_append(&ctx.observer, &obs[i].node);
	}

	lwm2m_rd_client_is_registred_fake.return_val = true;
	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	k_sleep(K_MSEC(1000));
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
	/* Let the engine thread finish an iteration that may still use ctx */
	k_sleep(K_MSEC(50));
	zassert_equal(get_zero_timeout_polls(), zero_polls, "Engine busy-polled %u times",
		      get_zero_timeout_polls());
}

static size_t notify_calls_for(struct observe_node *obs)
{
	size_t calls = 0;

	for (size_t i = 0; i < MIN(generate_notify_message_fake.call_count, FFF_ARG_HISTORY_LEN);
	     i++) {
		if (generate_notify_message_fake.arg1_history[i] == obs) {
			calls++;
		}
	}

	return calls;
}

ZTEST(lwm2m_engine, test_check_notifications_no_free_message)
{
	struct observe_node obs;

	(void)memset(&obs, 0x0, sizeof(obs));
	obs.last_timestamp = k_uptime_get();
	obs.event_timestamp = k_uptime_get() + 1U;

	generate_notify_message_fake.return_val = -EAGAIN;
	run_observations(&obs, 1, 0);
	zassert_true(generate_notify_message_fake.call_count > 1, "Notify not retried");
	zassert_equal(engine_observe_shedule_next_event_fake.call_count, 0,
		      "Observe event rescheduled without a notification");
}

ZTEST(lwm2m_engine, test_check_notifications_no_free_message_two_due)
{
	struct observe_node obs[2];
	int64_t now = k_uptime_get();

	(void)memset(obs, 0x0, sizeof(obs));
	for (size_t i = 0; i < ARRAY_SIZE(obs); i++) {
		obs[i].last_timestamp = now;
		obs[i].event_timestamp = now + 1U;
	}

	/* Neither observation can be served, both wait for a free message */
	generate_notify_message_fake.return_val = -EAGAIN;
	run_observations(obs, ARRAY_SIZE(obs), 0);
	zassert_true(notify_calls_for(&obs[0]) > 1, "Notify not retried");
	zassert_equal(notify_calls_for(&obs[1]), 0, "Second observation tried without a message");
	zassert_equal(engine_observe_shedule_next_event_fake.call_count, 0,
		      "Observe event rescheduled without a notification");
}

ZTEST(lwm2m_engine, test_check_notifications_build_error)
{
	struct observe_node obs[2];
	int ret_seq[] = {-ENOMEM, 0};
	int64_t now = k_uptime_get();

	(void)memset(obs, 0x0, sizeof(obs));
	for (size_t i = 0; i < ARRAY_SIZE(obs); i++) {
		obs[i].last_timestamp = now;
		obs[i].event_timestamp = now + 1U;
	}

	/* First observation cannot be built, the second one must still be served */
	SET_RETURN_SEQ(generate_notify_message, ret_seq, ARRAY_SIZE(ret_seq));
	engine_observe_shedule_next_event_fake.custom_fake = schedule_next_event_custom_fake;
	run_observations(obs, ARRAY_SIZE(obs), 0);
	zassert_equal(notify_calls_for(&obs[0]), 1, "Failed notify retried");
	zassert_equal(notify_calls_for(&obs[1]), 1, "Second observation not served");
	zassert_true(obs[0].event_timestamp > k_uptime_get(), "Failed observe not rescheduled");
	zassert_true(obs[1].event_timestamp > k_uptime_get(), "Served observe not rescheduled");
}

ZTEST(lwm2m_engine, test_check_notifications_two_due)
{
	struct observe_node obs[2];
	int64_t now = k_uptime_get();

	(void)memset(obs, 0x0, sizeof(obs));
	for (size_t i = 0; i < ARRAY_SIZE(obs); i++) {
		obs[i].last_timestamp = now;
		obs[i].event_timestamp = now + 1U;
	}

	/* One notification per pass, the second observation forces an immediate re-run */
	engine_observe_shedule_next_event_fake.custom_fake = schedule_next_event_custom_fake;
	run_observations(obs, ARRAY_SIZE(obs), 1);
	zassert_equal(generate_notify_message_fake.call_count, 2, "Unexpected notify count %u",
		      generate_notify_message_fake.call_count);
	zassert_equal_ptr(generate_notify_message_fake.arg1_history[0], &obs[0]);
	zassert_equal_ptr(generate_notify_message_fake.arg1_history[1], &obs[1]);
	zassert_true(obs[0].event_timestamp > k_uptime_get(), "First observe not rescheduled");
	zassert_true(obs[1].event_timestamp > k_uptime_get(), "Second observe not rescheduled");
}

ZTEST(lwm2m_engine, test_check_notifications_active_notify)
{
	struct observe_node obs;
	struct lwm2m_message msg;

	/* Due long ago, previous notification still unacknowledged */
	(void)memset(&obs, 0x0, sizeof(obs));
	obs.last_timestamp = 1;
	obs.event_timestamp = 1;
	obs.active_notify = &msg;

	run_observations(&obs, 1, 0);
	zassert_equal(generate_notify_message_fake.call_count, 0,
		      "Notify generated while previous one is active");
	zassert_true(obs.event_timestamp > 1, "Observe event not rescheduled");
}

ZTEST(lwm2m_engine, test_push_queued_buffers)
{
	int ret;
	struct lwm2m_ctx ctx;
	struct lwm2m_message msg;
	struct coap_pending pending;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	sys_slist_init(&ctx.queued_messages);
	msg.ctx = &ctx;
	msg.pending = &pending;
	sys_slist_append(&ctx.queued_messages, &msg.node);
	ret = lwm2m_push_queued_buffers(&ctx);
	zassert_equal(ret, 0);
}

ZTEST(lwm2m_engine, test_validate_write_access)
{
	int ret;
	struct lwm2m_ctx ctx;
	struct lwm2m_message msg;
	struct lwm2m_engine_res resources;
	struct lwm2m_engine_obj_inst obj_inst;
	struct lwm2m_engine_obj_field *obj_field = NULL;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.bootstrap_mode = true;
	msg.ctx = &ctx;
	msg.path = LWM2M_OBJ(LWM2M_OBJECT_SECURITY_ID, 0);
	obj_inst.resources = &resources;
	obj_inst.resource_count = 1U;
	ret = lwm2m_engine_validate_write_access(&msg, &obj_inst, &obj_field);
	zassert_equal(ret, 0);

	obj_inst.resource_count = 0U;
	ret = lwm2m_engine_validate_write_access(&msg, &obj_inst, &obj_field);
	zassert_equal(ret, -EINVAL);

	msg.path = LWM2M_OBJ(LWM2M_OBJECT_DEVICE_ID, 0);
	ret = lwm2m_engine_validate_write_access(&msg, &obj_inst, &obj_field);
	zassert_equal(ret, -EPERM);
}

ZTEST(lwm2m_engine, test_bootstrap_delete)
{
	int ret;
	struct lwm2m_message msg;

	msg.path = LWM2M_OBJ(LWM2M_OBJECT_SECURITY_ID, 0, 0);
	ret = bootstrap_delete(&msg);
	zassert_equal(ret, -EPERM);

	msg.path = LWM2M_OBJ(LWM2M_OBJECT_SECURITY_ID, 1);
	ret = bootstrap_delete(&msg);
	zassert_equal(ret, 0);
	zassert_equal(0, lwm2m_delete_obj_inst_fake.arg0_history[0]);
	zassert_equal(1, lwm2m_delete_obj_inst_fake.arg1_history[0]);


	struct lwm2m_engine_obj sec_obj = {.obj_id = 0};
	struct lwm2m_engine_obj_inst sec_inst = {
		.obj_inst_id = 2,
		.obj = &sec_obj
	};
	sys_slist_append(lwm2m_engine_obj_inst_list(), &sec_inst.node);

	msg.path = LWM2M_OBJ(LWM2M_OBJECT_SECURITY_ID);
	ret = bootstrap_delete(&msg);
	zassert_equal(ret, 0);
	zassert_equal(0, lwm2m_delete_obj_inst_fake.arg0_history[1]);
	zassert_equal(2, lwm2m_delete_obj_inst_fake.arg1_history[1]);

	msg.path = LWM2M_OBJ(LWM2M_OBJECT_DEVICE_ID, 0);
	ret = bootstrap_delete(&msg);
	zassert_equal(ret, -EPERM);
}

ZTEST(lwm2m_engine, test_retransmit_request)
{
	int ret;
	struct lwm2m_ctx ctx;
	struct coap_pending pending_1;
	struct coap_pending pending_2;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;
	ctx.remote_addr_storage.ss_family = NET_AF_INET;

	pending_1.t0 = k_uptime_get();
	pending_1.timeout = 200U;
	pending_1.retries = 0;
	ctx.pendings[0] = pending_1;

	pending_2.t0 = k_uptime_get();
	pending_2.timeout = 200U;
	pending_2.retries = 1;
	ctx.pendings[1] = pending_2;

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	/* wait for socket receive thread */
	k_sleep(K_MSEC(500));
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
	zassert_not_equal(lwm2m_reset_message_fake.call_count, 0, "Message was not reset");
	zassert_not_equal(lwm2m_send_message_async_fake.call_count, 0, "Message was not sent");
}

static struct coap_pending *due_pending;

static void make_pending_due_now(void)
{
	due_pending->t0 = k_uptime_get() - due_pending->timeout;
	set_poll_hook(NULL);
}

ZTEST(lwm2m_engine, test_retransmit_request_due_now)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;
	ctx.remote_addr_storage.ss_family = NET_AF_INET;

	ctx.pendings[0].t0 = k_uptime_get() + 10000;
	ctx.pendings[0].timeout = 200U;
	ctx.pendings[0].retries = 1;

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	due_pending = &ctx.pendings[0];
	set_poll_hook(make_pending_due_now);
	k_sleep(K_MSEC(100));
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
	/* Let the engine thread finish an iteration that may still use ctx */
	k_sleep(K_MSEC(50));
	zassert_not_equal(lwm2m_send_message_async_fake.call_count, 0, "Message was not sent");
	zassert_equal(get_zero_timeout_polls(), 0, "Engine busy-polled %u times",
		      get_zero_timeout_polls());
}

ZTEST(lwm2m_engine, test_socket_recv)
{
	int ret;
	struct lwm2m_ctx ctx;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	ctx.sock_fd = -1;

	set_socket_events(ZSOCK_POLLIN);

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	/* wait for socket receive thread */
	k_sleep(K_MSEC(1000));
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
	zassert_true(lwm2m_udp_receive_fake.call_count > 0);
}

ZTEST(lwm2m_engine, test_socket_send)
{
	int ret;
	struct lwm2m_ctx ctx;
	struct lwm2m_message msg;
	struct coap_pending pending;

	(void)memset(&ctx, 0x0, sizeof(ctx));

	k_mutex_init(&ctx.lock);
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	ctx.sock_fd = -1;
	sys_slist_init(&ctx.queued_messages);
	msg.ctx = &ctx;
	msg.pending = &pending;
	msg.type = COAP_TYPE_CON;
	sys_slist_append(&ctx.queued_messages, &msg.node);

	ret = lwm2m_push_queued_buffers(&ctx);
	zassert_equal(ret, 0);

	set_socket_events(ZSOCK_POLLOUT);

	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);
	/* wait for socket receive thread */
	k_sleep(K_MSEC(2000));
	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
	LOG_INF("Count %d", coap_pending_cycle_fake.call_count);
	zassert_equal(coap_pending_cycle_fake.call_count, 1, "coap_pending_cycle not called");
}

ZTEST(lwm2m_engine, test_security)
{
	struct lwm2m_ctx ctx;
	char host_name[10] = "my_host";

	(void)memset(&ctx, 0x0, sizeof(ctx));
	my_data_len = snprintk(my_buf, sizeof(my_buf), "-----BEGIN SOMETHING");

	k_mutex_init(&ctx.lock);
	ctx.remote_addr_storage.ss_family = NET_AF_INET;
	ctx.sock_fd = -1;
	ctx.load_credentials = NULL;
	ctx.desthostname = host_name;
	ctx.desthostnamelen = strlen(host_name);
	ctx.use_dtls = false;

	lwm2m_security_mode_fake.return_val = LWM2M_SECURITY_NOSEC;

	zassert_equal(lwm2m_engine_start(&ctx), 0);
	zassert_equal(lwm2m_engine_stop(&ctx), 0);

	ctx.use_dtls = true;
	zassert_equal(lwm2m_engine_start(&ctx), -EINVAL);
	zassert_equal(lwm2m_engine_stop(&ctx), 0);

	RESET_FAKE(z_impl_zsock_setsockopt);
	lwm2m_security_mode_fake.return_val = LWM2M_SECURITY_PSK;
	zassert_equal(lwm2m_engine_start(&ctx), 0);
	zassert_equal(z_impl_zsock_setsockopt_fake.arg2_history[0], ZSOCK_TLS_SEC_TAG_LIST);
	zassert_equal(z_impl_zsock_setsockopt_fake.arg2_history[1], ZSOCK_TLS_PEER_VERIFY);
	zassert_equal(z_impl_zsock_setsockopt_fake.arg2_history[2], ZSOCK_TLS_CIPHERSUITE_LIST);
	zassert_true(tls_credential_delete_fake.call_count > 3);
	zassert_true(tls_credential_add_fake.call_count == 2);
	zassert_equal(tls_credential_add_fake.arg1_history[0], TLS_CREDENTIAL_PSK_ID);
	zassert_equal(tls_credential_add_fake.arg1_history[1], TLS_CREDENTIAL_PSK);
	zassert_equal(lwm2m_engine_stop(&ctx), 0);

	RESET_FAKE(z_impl_zsock_setsockopt);
	RESET_FAKE(tls_credential_add);
	lwm2m_security_mode_fake.return_val = LWM2M_SECURITY_CERT;
	ctx.desthostname = NULL;
	zassert_equal(lwm2m_engine_start(&ctx), 0);
	zassert_equal(z_impl_zsock_setsockopt_fake.arg2_history[0], ZSOCK_TLS_SEC_TAG_LIST);
	zassert_equal(z_impl_zsock_setsockopt_fake.arg2_history[1], ZSOCK_TLS_PEER_VERIFY);
	zassert_equal(z_impl_zsock_setsockopt_fake.arg2_history[2], ZSOCK_TLS_CIPHERSUITE_LIST);
	zassert_true(tls_credential_add_fake.call_count == 3);
	zassert_equal(tls_credential_add_fake.arg1_history[0], TLS_CREDENTIAL_PUBLIC_CERTIFICATE);
	zassert_equal(tls_credential_add_fake.arg1_history[1], TLS_CREDENTIAL_PRIVATE_KEY);
	zassert_equal(tls_credential_add_fake.arg1_history[2], TLS_CREDENTIAL_CA_CERTIFICATE);
	zassert_equal(lwm2m_engine_stop(&ctx), 0);
}

static enum lwm2m_socket_states last_state;

static void socket_state(int fd, enum lwm2m_socket_states state)
{
	(void) fd;
	last_state = state;
}

ZTEST(lwm2m_engine, test_socket_state)
{
	int ret;
	struct lwm2m_ctx ctx = {
		.remote_addr_storage.ss_family = NET_AF_INET,
		.sock_fd = -1,
		.set_socket_state = socket_state,
	};
	struct lwm2m_message msg1 = {
		.ctx = &ctx,
		.type = COAP_TYPE_CON,
	};
	struct lwm2m_message msg2 = msg1;
	struct lwm2m_message ack = {
		.ctx = &ctx,
		.type = COAP_TYPE_ACK,
	};

	k_mutex_init(&ctx.lock);
	sys_slist_init(&ctx.pending_sends);
	ret = lwm2m_engine_start(&ctx);
	zassert_equal(ret, 0);

	/* One confimable in queue, should cause ONE_RESPONSE status */
	coap_pendings_count_fake.return_val = 1;
	sys_slist_append(&ctx.pending_sends, &msg1.node);
	set_socket_events(ZSOCK_POLLOUT);
	k_sleep(K_MSEC(100));
	zassert_equal(last_state, LWM2M_SOCKET_STATE_ONE_RESPONSE);

	/* More than one messages in queue, not empty, should cause ONGOING */
	coap_pendings_count_fake.return_val = 2;
	sys_slist_append(&ctx.pending_sends, &msg1.node);
	sys_slist_append(&ctx.pending_sends, &msg2.node);
	set_socket_events(ZSOCK_POLLOUT);
	k_sleep(K_MSEC(100));
	zassert_equal(last_state, LWM2M_SOCKET_STATE_ONGOING);

	/* Last out, while waiting for ACK to both, should still cause ONGOING */
	coap_pendings_count_fake.return_val = 2;
	set_socket_events(ZSOCK_POLLOUT);
	k_sleep(K_MSEC(100));
	zassert_equal(last_state, LWM2M_SOCKET_STATE_ONGOING);

	/* Only one Ack transmitting, nothing expected back -> LAST */
	coap_pendings_count_fake.return_val = 0;
	sys_slist_append(&ctx.pending_sends, &ack.node);
	set_socket_events(ZSOCK_POLLOUT);
	k_sleep(K_MSEC(100));
	zassert_equal(last_state, LWM2M_SOCKET_STATE_LAST);

	/* Socket suspended (as in QUEUE_RX_OFF), should cause NO_DATA */
	ret = lwm2m_socket_suspend(&ctx);
	zassert_equal(ret, 0);
	zassert_equal(last_state, LWM2M_SOCKET_STATE_NO_DATA);

	ret = lwm2m_engine_stop(&ctx);
	zassert_equal(ret, 0);
}
