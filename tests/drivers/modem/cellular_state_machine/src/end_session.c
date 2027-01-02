/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_helpers.h"

#include <zephyr/device.h>
#include <zephyr/drivers/cellular.h>
#include <zephyr/drivers/modem/modem_cellular.h>
#include <modem_cellular_test.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ppp.h>
#include <zephyr/ztest.h>

BUILD_ASSERT(IS_ENABLED(CONFIG_MODEM_CELLULAR_ON_DEMAND_CONNECT));
BUILD_ASSERT(IS_ENABLED(CONFIG_MODEM_CELLULAR_HANGUP_DEACTIVATE) ||
	     IS_ENABLED(CONFIG_MODEM_CELLULAR_HANGUP_DETACH));
BUILD_ASSERT(IS_ENABLED(CONFIG_MODEM_CELLULAR_DETACH_ON_POWER_OFF));

#define MODEM_NODE DT_NODELABEL(modem_on_demand)

/* A modem is detached only with detach and attach scripts in its vendor configuration */
#define DETACHES                                                                                   \
	(DT_PROP(MODEM_NODE, vendor_session_scripts) || DT_PROP(MODEM_NODE, cgatt_session_scripts))

/* Detach and attach commands, from the test commands or the AT+CGATT scripts */
#define DETACH_CMD                                                                                 \
	COND_CODE_1(DT_PROP(MODEM_NODE, vendor_session_scripts),                                   \
		    (MODEM_CELLULAR_TEST_DETACH_CMD), ("AT+CGATT=0"))
#define ATTACH_CMD                                                                                 \
	COND_CODE_1(DT_PROP(MODEM_NODE, vendor_session_scripts),                                   \
		    (MODEM_CELLULAR_TEST_ATTACH_CMD), ("AT+CGATT=1"))

/* A modem dialling the default PDP context carries the data call on the default EPS bearer */
#define DEFAULT_PDP_CTX (DT_PROP_OR(MODEM_NODE, zephyr_use_default_pdp_ctx, 0) == 1)

/*
 * The default bearer is detached at once, without being queried or deactivated. A modem that
 * cannot be detached deactivates the context whatever the hang-up choice.
 */
#define QUERIES     (!DEFAULT_PDP_CTX)
#define DEACTIVATES ((IS_ENABLED(CONFIG_MODEM_CELLULAR_HANGUP_DEACTIVATE) || !DETACHES) && QUERIES)

/* +CGACT lines reporting the data call's context active or not, next to another context */
#define CONTEXT_ACTIVE   "+CGACT: 1,1\r+CGACT: 2,0\r"
#define CONTEXT_INACTIVE "+CGACT: 1,0\r+CGACT: 2,1\r"

#define CONTEXT_QUERY_CMD "AT+CGACT?"
#define DEACTIVATE_CMD    "AT+CGACT=0,1"

static const struct device *const modem = DEVICE_DT_GET(MODEM_NODE);

static struct net_if *ppp_iface(void)
{
	struct net_if *iface = net_if_get_first_by_type(&NET_L2_GET_NAME(PPP));

	zassert_not_null(iface, "no PPP interface");
	return iface;
}

/* Boot until the driver parks waiting for the PPP interface to be admitted */
static void park(void)
{
	modem_restart(modem);
	if (DEFAULT_PDP_CTX) {
		/* No APN is configured, so the driver parks once the channels are set up */
		advance_to(modem, BOOT_DLCI2_SETUP);
		ok(TEST_BACKEND_PIPE_DLCI2);
		expect_read(TEST_BACKEND_PIPE_DLCI2);
	} else {
		advance_to(modem, BOOT_APN);
		ok(TEST_BACKEND_PIPE_DLCI1);
		expect_read(TEST_BACKEND_PIPE_DLCI1);
	}
	flush_driver_events();
}

/* Parked, the periodic script runs while nothing is dialled */
static void expect_parked(void)
{
	expect_line(TEST_BACKEND_PIPE_DLCI1, MODEM_CELLULAR_TEST_PERIODIC_CMD);
	ok(TEST_BACKEND_PIPE_DLCI1);
	expect_read(TEST_BACKEND_PIPE_DLCI1);
	expect_state(modem, TEST_BACKEND_STATE_CMUX);
}

/* Answer the dial and register, bringing the link up */
static void answer_dial(void)
{
	expect_line(TEST_BACKEND_PIPE_DLCI2, MODEM_CELLULAR_TEST_DIAL_CMD);
	ok(TEST_BACKEND_PIPE_DLCI2);
	registered(TEST_BACKEND_PIPE_DLCI1);
	expect_state(modem, TEST_BACKEND_STATE_LINK_UP);
}

/* Admit the interface, with the modem attached to the packet domain */
static void dial(void)
{
	zassert_ok(net_if_up(ppp_iface()));
	answer_dial();
}

/* Admit the interface after a detach, which the driver attaches again first */
static void attach_and_dial(void)
{
	zassert_ok(net_if_up(ppp_iface()));
	expect_line(TEST_BACKEND_PIPE_DLCI1, ATTACH_CMD);
	ok(TEST_BACKEND_PIPE_DLCI1);
	answer_dial();
}

/* Answer the PDP context query, reporting the data call's context as @p active */
static void answer_context_query(bool active)
{
	expect_line(TEST_BACKEND_PIPE_DLCI1, CONTEXT_QUERY_CMD);
	/* Contexts other than the data call's are ignored */
	test_backend_respond(TEST_BACKEND_PIPE_DLCI1, active ? CONTEXT_ACTIVE : CONTEXT_INACTIVE);
	ok(TEST_BACKEND_PIPE_DLCI1);
}

/* Bring the link up, then take the interface down */
static void dial_and_hang_up(void)
{
	park();
	dial();
	zassert_ok(net_if_down(ppp_iface()));
}

/* Answer the steps ending a data call left active, up to the detach command */
static void expect_detach(void)
{
	if (QUERIES) {
		answer_context_query(true);
	}
	if (DEACTIVATES) {
		expect_line(TEST_BACKEND_PIPE_DLCI1, DEACTIVATE_CMD);
		ok(TEST_BACKEND_PIPE_DLCI1);
		answer_context_query(true);
	}
	expect_line(TEST_BACKEND_PIPE_DLCI1, DETACH_CMD);
}

/* Answer the power-off following a suspend, detaching first when the modem can be detached */
static void expect_power_off(void)
{
	if (DETACHES) {
		expect_line(TEST_BACKEND_PIPE_DLCI1, DETACH_CMD);
		ok(TEST_BACKEND_PIPE_DLCI1);
	}
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SHUTDOWN_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	finish_suspend(modem);
}

/* Answer a hang-up that ends with a detach from the packet domain */
static void hang_up_with_detach(void)
{
	if (!DETACHES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	expect_detach();
	ok(TEST_BACKEND_PIPE_DLCI1);
	expect_parked();
}

/* An inactive context needs nothing more, and the next dial goes straight ahead */
ZTEST(modem_cellular_end_session, test_hangup_context_inactive)
{
	if (!QUERIES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	answer_context_query(false);
	expect_parked();
	dial();
}

/* A deactivation that takes effect leaves the modem attached, so the next dial needs no attach */
ZTEST(modem_cellular_end_session, test_hangup_deactivates)
{
	if (!DEACTIVATES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	answer_context_query(true);
	expect_line(TEST_BACKEND_PIPE_DLCI1, DEACTIVATE_CMD);
	ok(TEST_BACKEND_PIPE_DLCI1);
	answer_context_query(false);
	expect_parked();
	dial();
}

/* A context left active, as by an LTE modem answering OK, is ended with a detach. The next
 * dial attaches again first.
 */
ZTEST(modem_cellular_end_session, test_hangup_detaches)
{
	hang_up_with_detach();
	attach_and_dial();
}

/* A modem that cannot be detached keeps the context a deactivation left active, and its attach */
ZTEST(modem_cellular_end_session, test_hangup_context_left_active)
{
	if (DETACHES || !QUERIES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	answer_context_query(true);
	expect_line(TEST_BACKEND_PIPE_DLCI1, DEACTIVATE_CMD);
	ok(TEST_BACKEND_PIPE_DLCI1);
	answer_context_query(true);
	expect_parked();
	dial();
}

/* A refused deactivation falls back to a detach when the modem can be detached */
ZTEST(modem_cellular_end_session, test_hangup_deactivate_error)
{
	if (!DEACTIVATES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	answer_context_query(true);
	expect_line(TEST_BACKEND_PIPE_DLCI1, DEACTIVATE_CMD);
	respond_error(TEST_BACKEND_PIPE_DLCI1);
	if (DETACHES) {
		expect_line(TEST_BACKEND_PIPE_DLCI1, DETACH_CMD);
		ok(TEST_BACKEND_PIPE_DLCI1);
	}
	expect_parked();
}

/* An unanswered query leaves the context state unknown, so it is acted on */
ZTEST(modem_cellular_end_session, test_hangup_query_error)
{
	if (!QUERIES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	expect_line(TEST_BACKEND_PIPE_DLCI1, CONTEXT_QUERY_CMD);
	respond_error(TEST_BACKEND_PIPE_DLCI1);
	expect_line(TEST_BACKEND_PIPE_DLCI1, DEACTIVATES ? DEACTIVATE_CMD : DETACH_CMD);
}

/* A failed detach still parks, and the next dial attaches first in case the detach took effect */
ZTEST(modem_cellular_end_session, test_hangup_detach_error)
{
	if (!DETACHES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	if (QUERIES) {
		answer_context_query(true);
	}
	if (DEACTIVATES) {
		expect_line(TEST_BACKEND_PIPE_DLCI1, DEACTIVATE_CMD);
		respond_error(TEST_BACKEND_PIPE_DLCI1);
	}
	expect_line(TEST_BACKEND_PIPE_DLCI1, DETACH_CMD);
	respond_error(TEST_BACKEND_PIPE_DLCI1);
	expect_parked();
	attach_and_dial();
}

/* A failed attach is retried before dialling */
ZTEST(modem_cellular_end_session, test_attach_error)
{
	hang_up_with_detach();
	zassert_ok(net_if_up(ppp_iface()));
	expect_line(TEST_BACKEND_PIPE_DLCI1, ATTACH_CMD);
	respond_error(TEST_BACKEND_PIPE_DLCI1);
	expect_line(TEST_BACKEND_PIPE_DLCI1, ATTACH_CMD);
	ok(TEST_BACKEND_PIPE_DLCI1);
	answer_dial();
}

/* A hang-up during the attach abandons it, so DLCI1 is free again and the next dial attaches */
ZTEST(modem_cellular_end_session, test_hangup_while_attaching)
{
	hang_up_with_detach();
	zassert_ok(net_if_up(ppp_iface()));
	expect_line(TEST_BACKEND_PIPE_DLCI1, ATTACH_CMD);

	zassert_ok(net_if_down(ppp_iface()));
	expect_parked();
	attach_and_dial();
}

/* A suspend during the attach detaches, as the attach may have taken effect */
ZTEST(modem_cellular_end_session, test_suspend_while_attaching)
{
	hang_up_with_detach();
	zassert_ok(net_if_up(ppp_iface()));
	expect_line(TEST_BACKEND_PIPE_DLCI1, ATTACH_CMD);

	start_suspend(modem);
	expect_line(TEST_BACKEND_PIPE_DLCI1, DETACH_CMD);
	ok(TEST_BACKEND_PIPE_DLCI1);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SHUTDOWN_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	finish_suspend(modem);
}

/* An abandoned dial may have activated the context, so the session is ended */
ZTEST(modem_cellular_end_session, test_hangup_while_dialing)
{
	park();
	zassert_ok(net_if_up(ppp_iface()));
	expect_line(TEST_BACKEND_PIPE_DLCI2, MODEM_CELLULAR_TEST_DIAL_CMD);

	zassert_ok(net_if_down(ppp_iface()));
	if (QUERIES) {
		answer_context_query(false);
	} else {
		expect_line(TEST_BACKEND_PIPE_DLCI1, DETACH_CMD);
		ok(TEST_BACKEND_PIPE_DLCI1);
	}
	expect_parked();
}

/* Powering off detaches first when the modem can be detached, then shuts the modem down */
ZTEST(modem_cellular_end_session, test_suspend_parked)
{
	park();
	start_suspend(modem);
	expect_power_off();
}

/* With the link up, PPP is released and the detach ends the data call */
ZTEST(modem_cellular_end_session, test_suspend_link_up)
{
	park();
	dial();
	start_suspend(modem);
	expect_power_off();
}

/* A failed detach does not stop the power-off */
ZTEST(modem_cellular_end_session, test_suspend_detach_error)
{
	if (!DETACHES) {
		ztest_test_skip();
	}

	park();
	start_suspend(modem);
	expect_line(TEST_BACKEND_PIPE_DLCI1, DETACH_CMD);
	respond_error(TEST_BACKEND_PIPE_DLCI1);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SHUTDOWN_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	finish_suspend(modem);
}

/* A modem the hang-up detached is not detached again */
ZTEST(modem_cellular_end_session, test_suspend_after_detach)
{
	hang_up_with_detach();
	suspend_and_shutdown(modem);
}

/* A suspend during the hang-up skips to the power-off once the running step completes */
ZTEST(modem_cellular_end_session, test_suspend_during_hangup)
{
	if (!QUERIES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	expect_line(TEST_BACKEND_PIPE_DLCI1, CONTEXT_QUERY_CMD);
	start_suspend(modem);
	test_backend_respond(TEST_BACKEND_PIPE_DLCI1, CONTEXT_ACTIVE);
	ok(TEST_BACKEND_PIPE_DLCI1);
	expect_power_off();
}

static K_SEM_DEFINE(workqueue_hold, 0, 1);

static void hold_workqueue(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)k_sem_take(&workqueue_hold, K_FOREVER);
}

static void release_workqueue(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	k_sem_give(&workqueue_hold);
}

/* A suspend handled before the first step of the hang-up runs skips straight to the power-off */
ZTEST(modem_cellular_end_session, test_suspend_before_hangup_step)
{
	static K_WORK_DEFINE(hold_work, hold_workqueue);
	static K_TIMER_DEFINE(release_timer, release_workqueue, NULL);

	park();
	zassert_ok(net_if_up(ppp_iface()));
	expect_line(TEST_BACKEND_PIPE_DLCI2, MODEM_CELLULAR_TEST_DIAL_CMD);

	/*
	 * Hold the system workqueue, where the driver handles its events, until the hang-up
	 * and the suspend are both queued. The suspend is then handled before the timer that
	 * runs the first step of the hang-up expires.
	 */
	k_sem_reset(&workqueue_hold);
	zassert_equal(1, k_work_submit(&hold_work));
	k_timer_start(&release_timer, K_MSEC(100), K_NO_WAIT);
	zassert_ok(net_if_down(ppp_iface()));
	/* Let net_mgmt deliver the hang-up */
	k_sleep(K_MSEC(10));
	start_suspend(modem);
	expect_power_off();
}

/* The registration lost to a detach the driver requested is no outage */
ZTEST(modem_cellular_end_session, test_detach_not_counted)
{
	const struct cellular_stats *stats;
	uint32_t deregistrations;

	if (!IS_ENABLED(CONFIG_MODEM_CELLULAR_STATS) || !DETACHES) {
		ztest_test_skip();
	}

	dial_and_hang_up();
	stats = cellular_get_stats(modem);
	zassert_not_null(stats);
	deregistrations = stats->deregistrations;

	expect_detach();
	/* The modem reports the detach before answering */
	test_backend_respond(TEST_BACKEND_PIPE_DLCI1, "+CGEV: ME DETACH\r+CEREG: 1,0\r");
	ok(TEST_BACKEND_PIPE_DLCI1);
	expect_parked();
	zassert_equal(deregistrations, stats->deregistrations, "detach counted as deregistration");
	zassert_equal(0, stats->outage_ms, "detach counted as outage");
}

static void end_session_after(void *fixture)
{
	/* Taken down while the carrier is still on, see on_demand.c */
	if (net_if_is_admin_up(ppp_iface())) {
		zassert_ok(net_if_down(ppp_iface()));
	}

	modem_test_after(fixture);
}

ZTEST_SUITE(modem_cellular_end_session, NULL, modem_test_setup, modem_test_before,
	    end_session_after, NULL);
